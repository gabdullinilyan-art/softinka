# SO2 — структура проекта

Самостоятельный проект Windows x64 и Android. Текущая версия Windows DLL — **v136**. Все исходники и зависимости сборки находятся внутри `so2-clean/`.

## Структура

```text
so2-clean/
├── app/                       Точка входа Windows DLL
├── core/                      Общая инфраструктура, ELF, IL2CPP, ABI
│   └── memory/                Доступ к памяти
├── game/                      Данные игры, сущности, типы и offsets
├── features/
│   ├── aim/                   Выбор цели, сглаживание, silent bridge, auto-fire
│   ├── norec/                 Данные, сенсор, ввод и патчи recoil
│   ├── anti_aim/              Управление anti-aim и pitch
│   ├── features.cpp           Общая координация функций и настроек
│   └── features.hpp
├── mics/
│   ├── movement/              Bunnyhop и управление движением
│   ├── feedback/              События попаданий, damage bridge, hit sounds
│   ├── cosmetics/             Skins, gloves, local model, knife bundle
│   └── assets/                Загрузка AssetBundle и политика перезагрузки
├── visuals/
│   ├── render/                Графические backend и кадр
│   ├── ui/                    ImGui-меню, фон и ресурсы интерфейса
│   ├── esp/                   ESP, рамки и радар
│   ├── chams/                 Материалы, meshes и bridge
│   ├── visibility/            Обмен данными о видимости
│   ├── camera/                Проекция, камера и third-person
│   ├── world/                 Небо, туман и освещение
│   └── grenades/              Отображение траектории
├── loader/                    Windows GUI и Python backend
├── inject/                    C++ и Python компоненты загрузки DLL
├── guest/                     Android-компоненты и общие протоколы
│   ├── combined/              Сборка объединённой ARM64-библиотеки
│   ├── common/                Общая работа с диапазонами памяти
│   ├── silent/                Silent-компоненты и ABI
│   ├── anti_aim/              Гостевая часть anti-aim
│   ├── anti_wall/             Гостевая обработка препятствий
│   ├── assets/                Runtime bundles, модели, неба и тумана
│   ├── chams/                 Гостевой runtime chams
│   ├── damage/                Данные damage
│   ├── feedback/              События и геометрия попаданий
│   ├── grenade/               Расчёт физики траектории
│   ├── knife/                 Гостевой runtime модели ножа
│   ├── manualmap/             ELF-компоненты
│   ├── skin/                  Протоколы и каталоги skins/gloves
│   ├── visibility/            Гостевой runtime видимости
│   └── world/                 Гостевой runtime освещения
├── third_party/               ImGui, MinHook, шрифты и лицензии
├── assets/
│   └── android/               rain/model/fog/sky.bundle и JSON-описания
├── tools/
│   └── bunnyhop/              Отдельная Windows-утилита ввода
├── cmake/
│   ├── dependencies.cmake     Сторонние библиотеки
│   └── targets.cmake          Основные цели и упаковка ресурсов
├── scripts/
│   ├── build.ps1              Windows-сборка и необязательная Android-сборка
│   ├── build-guest.ps1        Android agent, загрузчики и ARM64 helper
│   └── find-ndk.ps1           Поиск Android NDK
├── docs/source-map.json       Соответствие старых и новых путей
├── CMakeLists.txt             Конфигурация проекта и имя DLL
├── build.bat                  Запуск сборки через PowerShell
└── README.md
```

Имя `mics` сохранено в запрошенном написании. Общая координация функций остаётся в `features/features.cpp`; отдельные модули разложены по назначению. `docs/source-map.json` помогает найти файл после переноса.

Исследовательская папка `ida_research` находится только в исходном дереве выше `so2-clean/` и в чистую копию не входит. Старые дампы, IDA-базы, архивы, логи, скриншоты и кэши также исключены.

## Зависимости

- Windows x64 и PowerShell 5.1 или 7.
- Visual Studio 2022 или 2026 с **Desktop development with C++**, MSVC x64, Windows SDK и MASM.
- CMake **3.21+**. Для Visual Studio 2026 требуется поддержка генератора `Visual Studio 18 2026`; подходит CMake из установленной Visual Studio.
- Python **3.11+** для backend лоадера и Android-сборки.
- Android NDK **r27c** с Windows LLVM toolchain для Android-компонентов.

ImGui, MinHook и шрифты включены в `third_party/`. Windows-сборка использует локальные зависимости. Для готовых bundle Unity Editor не требуется.

## Сборка

Полная Release-сборка Windows и Android из корня `so2-clean/`:

```powershell
.\build.bat -Guest
```

Только Windows:

```powershell
.\build.bat
```

Скрипт автоматически находит Visual Studio и CMake, выбирает x64-генератор и создаёт каталог `build/`. При необходимости параметры задаются явно:

```powershell
.\build.bat -Guest -NdkRoot "C:\path\android-ndk-r27c"
.\build.bat -Configuration Debug -BuildDirectory build-debug -Jobs 4
```

Прямые вызовы PowerShell:

```powershell
.\scripts\build.ps1 -Guest
.\scripts\build-guest.ps1 -NdkRoot "C:\path\android-ndk-r27c"
```

Поиск NDK использует `ANDROID_NDK_HOME`, `ANDROID_NDK_ROOT`, `%LOCALAPPDATA%/Android/Sdk/ndk/` и `%USERPROFILE%/Downloads/android-ndk-r27c`.

Android-сборка создаёт agent и загрузчики для `x86_64-linux-android28`, затем объединённую библиотеку для `aarch64-linux-android28`. Версия ARM64 helper берётся из имени DLL в `CMakeLists.txt`. В конце проверяются ELF собранной библиотеки, её экспорты, символы и встроенные сигнатуры.

## Результаты Release-сборки

```text
build/Release/
├── so2_cheat_v136.dll
├── so2_loader.exe
├── so2_injector.exe
├── so2_bunnyhop.exe
├── rain.bundle
├── model.bundle
├── fog.bundle
└── sky.bundle

guest/
├── out-root/
│   ├── agent
│   ├── remote_injector
│   └── remote_injector_manual
└── combined/out/
    └── libso2_combined_v136_arm64.so
```

Четыре bundle автоматически копируются из `assets/android/` рядом с DLL и должны оставаться рядом с ней. Необязательные `butterfly.bundle` и `butterfly.json` в копию не входят.

GUI-лоадер использует `loader/backend.py` и Python из PATH, поэтому `build/Release/` следует сохранять внутри дерева `so2-clean/`. Его стандартная пара — `build/Release/so2_cheat_v136.dll` и `guest/combined/out/libso2_combined_v136_arm64.so`.

`build/`, `guest/out-root/` и `guest/combined/out/` содержат генерируемые проекты, промежуточные файлы и готовые бинарники. Они создаются заново при сборке; исходники выше корня `so2-clean/` для неё не требуются.
