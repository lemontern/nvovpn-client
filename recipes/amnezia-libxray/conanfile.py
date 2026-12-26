from conan import ConanFile
from conan.tools.files import get, copy, download, replace_in_file
from conan.tools.layout import basic_layout
from conan.errors import ConanException, ConanInvalidConfiguration
from conan.tools.env import Environment

import filecmp
import json
import os
import re
import shutil
import stat

from pathlib import Path

class AmneziaLibxray(ConanFile):
    name = "amnezia-libxray"
    version = "1.0.0"
    settings = "os", "arch", "compiler"

    # NvoVPN: входы сборки закреплены файлами рядом с рецептом (они входят в его ревизию):
    #   pins.json      — гео-данные для assets/geo: ссылки на конкретные выпуски, суммы, отметка времени;
    #   geo_main.go    — замена main/main.go: строит описания .json из закреплённых .dat, ничего не скачивает;
    #   go.mod, go.sum — набор модулей Go, из которых собирается библиотека.
    # Апстримный build.sh брал всё это «самым свежим» в день сборки. Обновлять — правкой этих файлов;
    # сторож deploy/check_android_engine.py сверяет с ними собранный APK.
    exports = "pins.json", "geo_main.go", "go.mod", "go.sum"

    def configure(self):
        self.settings.rm_safe("compiler.libcxx")
        self.settings.rm_safe("compiler.cppstd")

    def layout(self):
        basic_layout(self, build_folder=".")

    def build_requirements(self):
        self.tool_requires("go/1.26.0")
    
    def validate(self):
        if self.settings.os != "Android":
            raise ConanInvalidConfiguration(f"{self.name} v{self.version} does not support {self.settings.os}")

    def _pins(self):
        with open(os.path.join(self.recipe_folder, "pins.json"), encoding="utf-8") as f:
            return json.load(f)

    def _xmobile_version(self):
        # gomobile и gobind ставятся той же версии, что golang.org/x/mobile в go.mod: одна версия — в одном месте.
        with open(os.path.join(self.recipe_folder, "go.mod"), encoding="utf-8") as f:
            found = re.search(r"^\s*golang\.org/x/mobile\s+(v[0-9A-Za-z.+-]+)\s*$", f.read(), re.MULTILINE)
        if not found:
            raise ConanException("go.mod рядом с рецептом не задаёт версию golang.org/x/mobile")
        return found.group(1)

    def source(self):
        get(self, "https://github.com/amnezia-vpn/amnezia-libxray/archive/refs/tags/v1.0.0.zip",
            sha256="0c50c5acd5063a9fc3cfbb5b3e11481d30cfa3762b3cb1d72130248ff498e9df", strip_root=True
        )
        # NvoVPN: гео-данные — конкретные выпуски со сверкой суммы (см. pins.json), а не «releases/latest».
        for name, src in self._pins()["geo"]["files"].items():
            download(self, src["url"], filename=f"nvo-{name}", sha256=src["sha256"])

    def generate(self):
        env = Environment()
        ndk_path_str = self.conf.get("tools.android:ndk_path")
        if ndk_path_str:
            ndk_path = Path(ndk_path_str)
            if len(ndk_path.parts) > 2:
                sdk_path = ndk_path.parents[1]
                env.define("ANDROID_HOME", str(sdk_path))
        env.vars(self).save_script("conan_provide_androidhome")

    def _patch_sources(self):
        build_path = os.path.join(self.build_folder, "build.sh")
        build_stat = os.stat(build_path)
        os.chmod(build_path, build_stat.st_mode | stat.S_IEXEC)

        # NvoVPN, правка 1 — не убивать рабочие go.mod/go.sum.
        # Апстримный build.sh перед сборкой делает `rm -f go.mod; go mod init; go mod tidy`,
        # то есть выбрасывает готовые файлы из релиза и резолвит зависимости заново из сети.
        # Именно на этом сборка и падала: путь модуля amnezia-xray-core снаружи больше
        # не резолвится «с нуля». При этом в архиве релиза лежит закреплённый go.mod
        # (amnezia-xray-core v1.260206.0), с которым всё скачивается и собирается —
        # проверено локально: go mod download, go build ./... и go vet проходят вчистую.
        # С правкой 5 вместо файлов релиза подставляются go.mod и go.sum из папки рецепта.
        replace_in_file(self, build_path,
            'prepare_go() {\n'
            '    rm -f go.mod\n'
            '    rm -f go.sum\n'
            '    go mod init github.com/amnezia-vpn/amnezia-libxray\n'
            '    go mod tidy\n'
            '}',
            'prepare_go() {\n'
            '    # NvoVPN: go.mod и go.sum не пересоздаём (их подставляет рецепт, см. правку 5).\n'
            '    go mod download\n'
            '}',
        )

        # NvoVPN, правка 2 — 16КБ-выравнивание страниц (требование Google Play).
        # libgojni.so из этого пакета оставалась единственной библиотекой в APK
        # с выравниванием 4КБ (114 из 115 остальных уже 16КБ).
        replace_in_file(self, build_path,
            '-ldflags="-w -s -buildid="',
            '-ldflags="-w -s -buildid= -extldflags=-Wl,-z,max-page-size=16384"',
        )

        # NvoVPN, правка 3 — сбой любого шага останавливает сборку.
        # В апстримном сценарии нет `set -e`: при неудаче шага он шёл дальше и завершался успехом, и библиотека
        # могла собраться без гео-данных либо не собраться вовсе, а ошибка всплывала далеко отсюда.
        replace_in_file(self, build_path, '#!/bin/bash\n', '#!/bin/bash\nset -e\n')

        # NvoVPN, правка 4 — гео-данные не скачиваются при сборке.
        # Апстримный main/main.go качал geosite.dat и geoip.dat по ссылкам «releases/latest» без сверки суммы
        # и писал в timestamp.txt время сборки: два APK одного коммита несли разные данные. Теперь файлы .dat
        # скачивает source() по pins.json, наш main.go строит из них описания .json, отметка времени постоянна.
        geo = self._pins()["geo"]
        if not re.fullmatch(r"[0-9]+", geo["timestamp"]):
            raise ConanException("pins.json: отметка времени гео-данных должна состоять из цифр")
        shutil.copyfile(os.path.join(self.recipe_folder, "geo_main.go"),
                        os.path.join(self.build_folder, "main", "main.go"))
        dat_dir = os.path.join(self.build_folder, "dat")
        os.makedirs(dat_dir, exist_ok=True)
        for name in geo["files"]:
            shutil.copyfile(os.path.join(self.source_folder, f"nvo-{name}"), os.path.join(dat_dir, name))
        replace_in_file(self, build_path,
            'download_geo() {\n'
            '    go run main/main.go\n'
            '}',
            'download_geo() {\n'
            '    # NvoVPN: файлы .dat уже лежат в dat/ (закреплены), здесь только строятся .json.\n'
            f'    go run main/main.go {geo["timestamp"]}\n'
            '}',
        )

        # NvoVPN, правка 5 — набор модулей Go закреплён.
        # Апстримный сценарий ставил gomobile@latest (gomobile init ставит ещё и gobind@latest) и делал go get
        # без версий. Это поднимало golang.org/x/mobile, а вслед за ним x/crypto, x/net, x/sys и другие до
        # последних на день сборки: версии библиотек шифрования и сети ядра менялись без коммита в хранилище.
        # Теперь go.mod и go.sum берутся из папки рецепта, gomobile и gobind ставятся той же версии, что
        # golang.org/x/mobile в go.mod, а go get и gomobile init не вызываются.
        for name in ("go.mod", "go.sum"):
            shutil.copyfile(os.path.join(self.recipe_folder, name), os.path.join(self.build_folder, name))
        xmobile = self._xmobile_version()
        replace_in_file(self, build_path,
            'prepare_gomobile() {\n'
            '    go install golang.org/x/mobile/cmd/gomobile@latest\n'
            '    go get golang.org/x/mobile/cmd/gobind\n'
            '    export PATH=~/go/bin:$PATH\n'
            '    gomobile init\n'
            '    go get -d golang.org/x/mobile/cmd/gomobile\n'
            '}',
            'prepare_gomobile() {\n'
            '    # NvoVPN: версии закреплены, go.mod сборкой не меняется.\n'
            f'    go install golang.org/x/mobile/cmd/gomobile@{xmobile}\n'
            f'    go install golang.org/x/mobile/cmd/gobind@{xmobile}\n'
            '    export PATH="$(go env GOPATH)/bin:$PATH"\n'
            '}',
        )

    def build(self):
        self._patch_sources()
        self.run("./build.sh android")
        # Сборка не должна менять набор модулей: изменился go.mod или go.sum — закрепление не сработало.
        for name in ("go.mod", "go.sum"):
            if not filecmp.cmp(os.path.join(self.recipe_folder, name), os.path.join(self.build_folder, name), shallow=False):
                raise ConanException(f"{name} изменился во время сборки: набор модулей Go не закреплён")
        if not os.path.isfile(os.path.join(self.build_folder, "libxray.aar")):
            raise ConanException("libxray.aar не собран")

    def package(self):
        copy(self, "libxray.aar", src=self.build_folder, dst=os.path.join(self.package_folder, "aar"))

    def package_info(self):
        self.cpp_info.set_property("cmake_extra_variables", {
            "AMNEZIA_LIBXRAY_PATH": os.path.join(self.package_folder, "aar", "libxray.aar"),
        })
