#!/usr/bin/env python3
"""
Сторож входов сборки ядра xray под Android. Сверяет собранный APK или AAB с тем, что закреплено в хранилище:

  1) гео-данные assets/geo/*: суммы geosite.dat и geoip.dat, производных geosite.json и geoip.json и
     содержимое timestamp.txt — с recipes/amnezia-libxray/pins.json;
  2) модули Go, вшитые в libgojni.so каждой архитектуры: каждый модуль библиотеки должен стоять
     в recipes/amnezia-libxray/go.mod с той же версией, а его сумма — совпадать с go.sum.

Зачем: апстримный build.sh библиотеки при каждой сборке брал «самые свежие» гео-данные и модули Go, и два APK
одного коммита различались содержимым. Рецепт recipes/amnezia-libxray это закрепляет; сторож ловит случай,
когда закрепление перестало действовать (изменился апстримный сценарий, рецепт, способ сборки).

Использование: python3 check_android_engine.py <path-to.apk|.aab> [каталог рецепта]
Код выхода: 0 — совпало; 1 — расхождение или файл не разобран.
"""
import hashlib
import json
import os
import re
import sys
import zipfile

GEO_DIR = "assets/geo/"
ENGINE_LIB = "libgojni.so"
# Строка сведений о сборке, которые компилятор Go вшивает в библиотеку: «dep<TAB>модуль<TAB>версия<TAB>сумма».
DEP_LINE = re.compile(rb"dep\t([^\t\n\x00]+)\t(v[^\t\n\x00]+)\t(h1:[A-Za-z0-9+/=]+)?")
REQUIRE_LINE = re.compile(r"^\s*(?:require\s+)?([^\s()]+)\s+(v\S+)")


def read_go_mod(path):
    """Имя нашего модуля и словарь «модуль → версия» из строк require."""
    module, requires = None, {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.split("//")[0].rstrip()
            if line.startswith("module "):
                module = line.split()[1]
                continue
            m = REQUIRE_LINE.match(line)
            if m and m.group(1) not in ("module", "go", "toolchain"):
                requires[m.group(1)] = m.group(2)
    return module, requires


def read_go_sum(path):
    """Словарь «(модуль, версия) → сумма содержимого» (строки без /go.mod)."""
    sums = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            parts = line.split()
            if len(parts) == 3 and not parts[1].endswith("/go.mod"):
                sums[(parts[0], parts[1])] = parts[2]
    return sums


def check_geo(z, names, pins, problems):
    geo = pins["geo"]
    expected = {name: src["sha256"] for name, src in geo["files"].items()}
    expected.update(geo["derived"])
    found = {}
    for name in names:
        # APK: assets/geo/<файл> ; AAB: base/assets/geo/<файл>
        if ("/" + name).rpartition("/" + GEO_DIR)[1]:
            found[name.rsplit("/", 1)[1]] = name
    for short, want in sorted(expected.items()):
        if short not in found:
            problems.append(f"гео-данные: нет файла {GEO_DIR}{short}")
            continue
        got = hashlib.sha256(z.read(found[short])).hexdigest()
        if got != want:
            problems.append(f"гео-данные: {short} — сумма {got}, закреплена {want}")
    if "timestamp.txt" not in found:
        problems.append(f"гео-данные: нет файла {GEO_DIR}timestamp.txt")
    else:
        got = z.read(found["timestamp.txt"]).decode("utf-8", "replace").strip()
        if got != geo["timestamp"]:
            problems.append(f"гео-данные: timestamp.txt — «{got}», закреплено «{geo['timestamp']}»")
    extra = sorted(set(found) - set(expected) - {"timestamp.txt"})
    if extra:
        problems.append("гео-данные: лишние файлы — " + ", ".join(extra))
    return len(found)


def check_modules(z, names, module, requires, sums, problems):
    # APK: lib/<abi>/libgojni.so ; AAB: base/lib/<abi>/libgojni.so ; сама библиотека .aar: jni/<abi>/libgojni.so
    libs = [n for n in names if n.rsplit("/", 1)[-1] == ENGINE_LIB]
    if not libs:
        problems.append(f"модули Go: в файле нет ни одной {ENGINE_LIB}")
    total = 0
    for lib in sorted(libs):
        deps = {}
        for mod, ver, h1 in DEP_LINE.findall(z.read(lib)):
            mod, ver, h1 = mod.decode(), ver.decode(), h1.decode()
            if mod == module:
                continue  # сам собираемый модуль подставляется из каталога сборки
            if deps.setdefault(mod, (ver, h1)) != (ver, h1):
                problems.append(f"модули Go: {lib} — модуль {mod} записан с разными версиями")
        if not deps:
            problems.append(f"модули Go: {lib} — сведения о сборке не найдены")
            continue
        total += len(deps)
        for mod, (ver, h1) in sorted(deps.items()):
            want = requires.get(mod)
            if want is None:
                problems.append(f"модули Go: {lib} — {mod} {ver} нет в go.mod")
            elif want != ver:
                problems.append(f"модули Go: {lib} — {mod} версии {ver}, в go.mod {want}")
            elif h1 and sums.get((mod, ver)) != h1:
                problems.append(f"модули Go: {lib} — {mod} {ver}: сумма {h1}, в go.sum {sums.get((mod, ver))}")
        print(f"   {lib}: модулей {len(deps)}")
    return total


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: check_android_engine.py <apk|aab> [recipe dir]")
        return 1
    path = sys.argv[1]
    here = os.path.dirname(os.path.abspath(__file__))
    recipe = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, "..", "recipes", "amnezia-libxray")
    with open(os.path.join(recipe, "pins.json"), encoding="utf-8") as f:
        pins = json.load(f)
    module, requires = read_go_mod(os.path.join(recipe, "go.mod"))
    sums = read_go_sum(os.path.join(recipe, "go.sum"))
    if not module or not requires:
        print(f"✗ не разобран {os.path.join(recipe, 'go.mod')}")
        return 1

    problems = []
    print(f"Проверяю входы сборки ядра xray: {path}")
    with zipfile.ZipFile(path) as z:
        names = z.namelist()
        geo_files = check_geo(z, names, pins, problems)
        modules = check_modules(z, names, module, requires, sums, problems)
    print(f"   гео-файлов: {geo_files}, модулей Go во всех библиотеках: {modules}")
    if problems:
        print(f"✗ входы сборки НЕ совпали с закреплёнными ({len(problems)}):")
        for p in problems:
            print("   " + p)
        return 1
    print("✓ гео-данные и модули Go совпали с закреплёнными в recipes/amnezia-libxray")
    return 0


if __name__ == "__main__":
    sys.exit(main())
