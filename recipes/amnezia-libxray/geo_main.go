// NvoVPN: замена main/main.go из amnezia-libxray на время сборки библиотеки для Android (см. conanfile.py).
//
// Исходный файл при каждой сборке скачивал geosite.dat и geoip.dat по ссылкам «releases/latest» без сверки
// суммы и писал в timestamp.txt время сборки, поэтому содержимое APK зависело от дня сборки.
// Здесь файлы .dat уже лежат в каталоге dat: их кладёт рецепт по ссылкам и суммам из pins.json. Из них, как и
// раньше, строятся описания .json, а отметка времени приходит аргументом и тоже берётся из pins.json.
package main

import (
	"fmt"
	"os"
	"path"

	libXray "github.com/amnezia-vpn/amnezia-libxray"
	"github.com/amnezia-vpn/amnezia-libxray/nodep"
)

func fail(what string, detail interface{}) {
	fmt.Println(what, detail)
	os.Exit(1)
}

func main() {
	if len(os.Args) != 2 || os.Args[1] == "" {
		fail("usage:", "go run main/main.go <timestamp>")
	}
	cwd, err := os.Getwd()
	if err != nil {
		fail("getwd:", err)
	}
	datDir := path.Join(cwd, "dat")
	for _, name := range []string{"geosite.dat", "geoip.dat"} {
		if _, err := os.Stat(path.Join(datDir, name)); err != nil {
			fail("geo data file is missing:", err)
		}
	}
	if result := libXray.LoadGeoData(datDir, "geosite", "domain"); len(result) != 0 {
		fail("load geosite:", result)
	}
	if result := libXray.LoadGeoData(datDir, "geoip", "ip"); len(result) != 0 {
		fail("load geoip:", result)
	}
	if err := nodep.WriteText(os.Args[1], path.Join(datDir, "timestamp.txt")); err != nil {
		fail("timestamp:", err)
	}
}
