# Сборка и конфигурация

## Сборка

Зависимости: GNU Make, PSPDEV с PSPSDK, mbedTLS 2.28, cJSON, FreeType и libjpeg-turbo.
Для первой сборки также нужны `curl`, `sha256sum` и `tar` с поддержкой XZ:
сборка загружает FFmpeg 6.1.2, сверяет контрольную сумму и статически
компонует декодер H.264 и демультиплексор MP4 в приложение.
Шрифты встраиваются в EBOOT из `assets/fonts/`. Проверенная
конфигурация: PSPDEV `v20261203`, GCC `15.2.0`, mbedTLS `2.28.10`.
`psp-config` ищется в `PATH` либо в `$(PSPDEV)/bin`.

```sh
make -j4 PSPDEV=/path/to/pspdev WIFI_PROFILE=2
```

| Цель | Результат |
|---|---|
| `make` | `build/profile-1/EBOOT.PBP` |
| `make WIFI_PROFILE=2` | `build/profile-2/EBOOT.PBP` |
| `make clean WIFI_PROFILE=2` | Очистка артефактов профиля №2 |
| `make rebuild WIFI_PROFILE=2` | Очистка и пересборка профиля №2 |

`WIFI_PROFILE` задаёт предпочтительный сохранённый профиль инфраструктуры PSP
от 1 до 9. При его отсутствии приложение ищет другой сохранённый профиль.
Рядом с EBOOT сборка оставляет ELF, PRX и `PARAM.SFO`. Иконка `ICON0.PNG`
(144×80) упаковывается из `assets/branding/`; исходник — `icon0.svg`.

## Файлы на PSP

Каталог приложения — `ms0:/PSP/GAME/Hikari/` или `ef0:/PSP/GAME/Hikari/`
для внутренней памяти PSP Go. Приложение определяет пути относительно EBOOT.

| Файл | Назначение |
|---|---|
| `EBOOT.PBP` | Приложение и его иконка в меню PSP |
| `config/token.txt` | Токен Anixart открытым текстом: 1–256 печатных ASCII-байт без пробелов; допустим LF/CRLF |
| `config/profile.txt` | ID профиля, связанный с отпечатком текущего токена |
| `settings.ini` | Язык интерфейса, постеры в списках (`list_posters`) и показ спойлеров |
| `cache/artwork/` | До 96 записей с оригиналами JPEG; до 72 МиБ полезных данных |
| `hikari.log` | Журнал запусков: сеть, этапы OSK, статусы HTTP/API и пик JSON-выделений |
| `progress/` | Локальные отметки серий и время просмотра |

После успешного входа через OSK приложение сохраняет токен и ID профиля при его наличии. Чтение
и проверка токена выполняются при каждом запуске. Ошибка сохранения не
закрывает активную сессию. Файлы `.tmp` и `.bak` используются при замене
токена и исключены из Git. Пароли, токены и тела HTTP-ответов не журналируются.

## USB-отладка

Для USB-консоли запустите PSPLink из меню игр, выйдя из режима USB-накопителя.
На ПК откройте два терминала из каталога сборки Hikari:

```sh
"$PSPDEV/bin/usbhostfs_pc" -n "$PWD"
"$PSPDEV/bin/pspsh"
```

В `pspsh` доступны `ver`, `meminfo 2`, `thlist`, `modlist` и
`ld ms0:/PSP/GAME/Hikari/hikari_net_test.prx`. Hikari дублирует журнал в stdout.
При запуске через PSPLink путь к PRX должен вести в каталог Hikari, чтобы
приложение нашло конфигурацию. Смена EBOOT через ARK может прервать USB-сессию.

## Проверки

`sh tests/run.sh` запускает тесты HTTP, cJSON, каталога и файлов токена под
ASan/UBSan. Для хостовой библиотеки cJSON вне стандартного пути скрипта
используется `CJSON_LIB=/path/to/libcjson.so`; SDK задаётся через `PSPDEV`.

Исходный архив FFmpeg и собранные статические библиотеки находятся в
`build/ffmpeg/`; лицензионные условия FFmpeg и текст LGPL 2.1 — в файлах
`LICENSE.md` и `COPYING.LGPLv2.1` в этом архиве. Для пересборки с изменённым
FFmpeg замените библиотеки из `build/ffmpeg/ffmpeg-6.1.2/` и снова запустите `make`.

На PSP‑3000 с ARK для `v0.3.1` подтверждены Wi-Fi-профиль №2, NTP, два диалога
OSK со штатным завершением, HTTP 200 / API `code:0` для входа и каталога,
и сохранённый журнал. Зафиксированный пик выделений cJSON — 662 131 байт.
Замер не включает HTTP-буфер, TLS и остальные структуры приложения.
Журнал PSP для `dev.3` подтверждает чтение сохранённого токена, получение
каталога и запросы к спискам. Для текущей `0.4.5` дополнительно проверяются
выбор плейлиста Libria, разбор HLS и очистка локальной сессии. Воспроизведение
на устройстве не входит в хостовые тесты.

## Сборка домашнего хаба

Для Windows x86-64 и Linux x86-64 запустите на целевой ОС с Python 3.12 или 3.13:

```sh
python -m pip install -r tools/hub-requirements.txt
python tools/build-hub-desktop.py
```

Результат — один исполняемый файл в `build/hub/` со встроенным FFmpeg.
Для Linux нужна версия glibc не ниже версии в среде сборки.
Для Android нужны JDK 17, Android SDK Platform 36, Gradle 8.14.x и Python 3.13
для сборки Chaquopy:

```sh
sh tools/build-hub-android.sh
```

Скрипт проверяет контрольную сумму FFmpegKit и копирует APK в `build/hub/`.
APK подписан отладочным ключом Android SDK; для обновляемого публичного
выпуска нужен постоянный ключ релиза. Android использует
[FFmpegKit 7.1.7](https://github.com/ffmpegkit-maintained/ffmpeg/tree/v7.1.7-lts-android),
а Windows/Linux — [FFmpeg из imageio-ffmpeg](https://github.com/imageio/imageio-ffmpeg).
Исходники и параметры сборки доступны у поставщиков [двоичных сборок Linux](https://github.com/BtbN/FFmpeg-Builds)
и [Windows](https://www.gyan.dev/ffmpeg/builds/).
