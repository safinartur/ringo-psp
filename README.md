# The friends of Ringo Ishikawa на PSP

Порт игры на PSP. Работает на всех моделях, начиная с PSP-1000. В основе движок [Butterscotch](https://github.com/ButterscotchRunner/Butterscotch): это открытая замена движка GameMaker. Сюда добавлена поддержка PSP и правки под Ringo.

Файлов игры в репозитории нет. Нужна своя копия из [Steam](https://store.steampowered.com/app/846110/), из неё скрипт делает файлы для PSP.

[English below](#english)

## Установка

Нужна PSP с кастомной прошивкой (ARK, PRO или LME) и компьютер с Linux или Windows с WSL.

1. Поставь пакеты для сборки:
   ```
   sudo apt install git cmake build-essential python3-venv ffmpeg
   ```
2. Скачай репозиторий:
   ```
   git clone https://github.com/safinartur/ringo-psp.git
   cd ringo-psp
   ```
3. Найди папку игры в Steam: «Свойства → Установленные файлы → Обзор». Нужен файл `data.win` из неё. Запусти:
   ```
   ./ringo/convert.sh "/путь/к/папке/игры" RINGO
   ```
   Это займёт несколько минут.
4. Положи в папку `RINGO` файл `release/EBOOT.PBP`.
5. Скопируй папку `RINGO` на карту памяти в `PSP/GAME/`. Получится `PSP/GAME/RINGO`.

Сохранения лежат в той же папке: `SAVE.DB` и `SV_ST.DB`.

## Что пришлось сделать

У PSP-1000 для программ 24 МБ памяти и процессор 333 МГц. Игра на ПК занимает в памяти сотни мегабайт, поэтому почти всё пришлось переделать.

- **Картинки.** Все спрайты переупакованы в страницы до 512×512 с палитрой на 16 или 256 цветов. Видеочип PSP рисует такие напрямую. Страницы сжаты LZ4 и лежат в одном файле `texturas.utpt` (4,4 МБ). Игра читает их с карты по мере надобности и держит последние в кэше на 7 МБ.
- **Звук.** Всё переведено в моно 22 кГц, 8 бит μ-law, и читается с карты кусками. Смешивается без распаковки, через таблицу.
- **data.win** без картинок и звуков: вместо 120 МБ остаётся 9 МБ.
- **Код игры** заранее готовится на компьютере (`CODE.BIN`). Скрипты читаются с карты, когда нужны. Из текстов оставлены русский и английский, остальные языки в память не влезают.
- **Память.** Если её не хватает, кэш сам отдаёт страницы. Их потом можно перечитать с карты, поэтому игра не падает.
- **Скорость.** Процессор переключается на 333 МГц, вершины пишутся сразу в список команд видеочипа без лишних копий.
- **Ошибки движка,** найденные по ходу. Например, проверка столкновений прямоугольником нулевой высоты: из-за неё Ринго падал с балкона.
- Игра запускается и из папки, и из ISO-образа. Из образа сохранения пишутся на карту в `PSP/RINGO_SAVE`.

Журнал работы пишется рядом с игрой: `ringo_log_NNN.txt`.

## Известные проблемы

- В меню паузы на фоне пропадают персонажи. Игра делает снимок экрана, а на PSP это пока не работает.

## Сборка EBOOT

Через docker:
```
docker run --rm -v "$PWD":/src -w /src pspdev/pspdev:latest sh -c \
  'cmake -S . -B build-psp -DPLATFORM=psp -DCMAKE_BUILD_TYPE=Release -DENABLE_WAD14=OFF -DENABLE_WAD17=OFF && cmake --build build-psp -j4'
```
Готовый файл: `build-psp/EBOOT.PBP`. Если положить в `psp-assets/` картинки `ICON0.PNG` (144×80) и `PIC1.PNG` (480×272), у игры в меню PSP будет иконка и фон.

## Лицензия

AGPL-3.0, как у Butterscotch (см. `LICENSE` и `BUTTERSCOTCH.md`). Игра принадлежит её авторам. Здесь только движок и инструменты.

---

## English

A PSP port of The friends of Ringo Ishikawa, running on every model from the PSP-1000 up. It is built on [Butterscotch](https://github.com/ButterscotchRunner/Butterscotch), an open re-implementation of the GameMaker runner, with PSP support and fixes for this game added.

No game files are included. You need your own copy from [Steam](https://store.steampowered.com/app/846110/).

**Install** (Linux or WSL, a PSP with custom firmware such as ARK, PRO or LME):
```
sudo apt install git cmake build-essential python3-venv ffmpeg
git clone https://github.com/safinartur/ringo-psp.git
cd ringo-psp
./ringo/convert.sh "/path/to/game/folder" RINGO
cp release/EBOOT.PBP RINGO/
```
Then copy the `RINGO` folder to `PSP/GAME/` on the memory card.

**What was done to make it fit in 24 MB and run at 333 MHz:**
- sprites repacked into 4/8-bit palette pages, LZ4-compressed and streamed from the card into a 7 MB cache;
- all audio as mono 22 kHz 8-bit μ-law, streamed from the card;
- data.win stripped from 120 MB to 9 MB;
- game bytecode prepared on the PC, scripts loaded on demand;
- only the Russian and English texts are kept;
- caches give memory back instead of crashing;
- several engine bugs fixed.

**Known issue:** characters disappear from the pause menu background.

**License:** AGPL-3.0, like Butterscotch. The game belongs to its authors.
