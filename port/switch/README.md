# ReKANGED для Nintendo Switch

Homebrew-порт (NRO) статической рекомпиляции *True Crime: Streets of LA* (Xbox, PAL). Код игры переведён из x86 в
AArch64 при сборке, графика идёт через Vulkan (Mesa NVK), звук через audout, ввод через hid. Файлов игры в NRO нет.

**Состояние:** ранняя версия. На консоли запускается и доходит до игры, в портативном режиме было 8–14 кадров/с.
Исправление вылета при загрузке миссии и ускорение рендера собраны, но на консоли ещё не проверены.

## Установка

Нужна Switch с Atmosphère. На SD-карте:

```
/switch/rekanged/rekanged.nro
/switch/rekanged/game/default.xbe
/switch/rekanged/game/Data/...          вся папка Data с диска
```

1. Скопируйте файлы, как показано выше. `default.xbe` должен быть от того же издания, из которого собран NRO:
   европейского пятиязычного. Дамп диска и копия из xiso подходят оба, другое издание порт отклонит с сообщением.
2. Запускайте с **полной памятью**: удерживая R, откройте любую установленную игру и выберите порт в hbmenu.
   Через «Альбом» памяти не хватит.
3. При первом запуске создаются `settings.toml`, `logs`, `hdd` (сохранения) и `cache` (шейдеры). Пока кэш шейдеров
   пуст, возможны рывки.

Если игра не запустилась или вылетела, смотрите `/switch/rekanged/logs`.

## Настройки

Всё описано в `settings.toml`. Если не хватает производительности: `fps_cap = 30`, затем `render_scale = 0.75`,
затем `wide_screen = false`. SCREEN, FPS и BOSS TRACK меняются и в меню самой игры, порт записывает их обратно в файл.

## Отличия от версии для PC

- В DISPLAY нет пунктов DISPLAY MODE и RESOLUTION: они относятся к окну. Размер вывода задаётся в `settings.toml`.
- Название песни не рисуется на экране, оно только пишется в журнал.
- Нет окна первоначальной настройки (и перекодирования песен из PC-версии), system link, вывода 5.1 и запуска из ISO.
- Файлы `Data/City` (около 210 МБ) в фоне загружаются в память, чтобы город не ждал SD-карту.

## Сборка

### Одной командой

`build_nro.bat` в корне репозитория проверяет инструменты и `default.xbe`, собирает рекомпилятор, генерирует код игры,
собирает NRO и раскладывает его в `release/nro` так, как он должен лежать на SD-карте.

Заранее нужны:

- [devkitPro](https://devkitpro.org/wiki/Getting_Started) с поддержкой Switch. Недостающие пакеты поставит
  `build_nro.bat --install-deps`.
- Готовые библиотеки для Switch, в репозитории их нет: `third_party/nvk` (`lib/libvulkan.a` и `include`, mesa-switch NVK,
  Mesa 26.2.1) и `third_party/glslang` (`lib/libglslang.a`, `lib/libglslang-default-resource-limits.a` и `include`,
  glslang 15.4). Они вместе со скриптами сборки лежат в релизе
  [switch-port-v0.2](https://github.com/VadimVF2312/ReKANGED/releases/tag/switch-port-v0.2): скачайте
  `rekanged-nro-build-tool-v0.2.zip` и скопируйте его содержимое (`build_nro.bat`, `scripts/`, `third_party/`) в корень
  репозитория. Другие папки задаются через `--nvk` и `--glslang`.
- Интернет при первой сборке: CMake скачает Zydis и toml++.
- Свой `default.xbe` в `assets/` либо образ диска.

| Команда | Что делает |
|---|---|
| `build_nro.bat` | собирает из `assets/default.xbe` |
| `build_nro.bat --iso game.iso` | сначала достаёт `default.xbe` из образа (можно перетащить `.iso` на файл) |
| `build_nro.bat --check` | только проверяет, всё ли готово к сборке |
| `build_nro.bat --clean` | собирает NRO с нуля |
| `build_nro.bat --help` | все параметры |

Повторный запуск пересобирает только то, что изменилось. Издание диска определяется само. В Linux и macOS то же самое
делает `bash scripts/build_nro.sh` (без `--iso`); там он не проверялся.

### Вручную

Нужны devkitPro (`switch-dev`, `switch-pkg-config`, `switch-zlib`, `switch-libzstd`, `switch-libexpat`), CMake, Ninja, Git
и компилятор C++ для компьютера.

1. Положите `default.xbe` в `assets/`.
2. Сгенерируйте код игры в `generated/game`: обычной сборкой для Windows (`build.bat`) либо только рекомпилятором:
   `cmake -S port/host-tools -B build/host -G Ninja`, `ninja -C build/host`, затем из корня репозитория
   `xbe_recomp config/game.toml --xdk sdk/xdk`.
3. Положите в `third_party/` готовые библиотеки для Switch (их можно взять из релиза
   `rekanged-nro-build-tool-v0.2.zip`, см. выше): `nvk/lib/libvulkan.a` и `nvk/include` (mesa-switch NVK),
   `glslang/lib/libglslang.a`, `libglslang-default-resource-limits.a` и `glslang/include` (glslang 15.4).
4. В оболочке msys2 из devkitPro, из корня репозитория:

```
export PATH=/opt/devkitpro/devkitA64/bin:/opt/devkitpro/tools/bin:$PATH
cmake -S port/switch -B build/switch -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake -DCMAKE_BUILD_TYPE=Release
ninja -C build/switch
```

Готовый файл: `build/switch/rekanged.nro`. Для английского издания (`config/game_en.toml`) есть
`-DREKANGED_EN_DISC=ON`; этот вариант не собирался.

## Авторы и лицензии

- [ReKANGED](https://github.com/technicrain0/ReKANGED): порт игры на PC, хуки, исправления.
- [XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp) (MIT): рекомпилятор и среда выполнения.
- [LittleRecomp](https://github.com/erickgxbriel/littlerecomp): ARM64-слой и рендерер Vulkan (`port/vulkan`), основан на
  [efm-games/scarface-recomp](https://github.com/efm-games/scarface-recomp).
- scarfacenx, порт Scarface на Switch: платформенный слой, на котором основан `port/switch`.
- Mesa NVK, glslang, libnx, devkitPro.

У LittleRecomp и scarface-recomp явной лицензии найти не удалось. Прежде чем публиковать код или сборку, получите
разрешение их авторов. NRO содержит код, полученный из `default.xbe`, поэтому распространять готовый файл нельзя.
