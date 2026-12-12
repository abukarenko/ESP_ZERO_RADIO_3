# ESP_ZERO_RADIO_3

Доработанная версия интернет-радио на ESP32-S3 Zero + VS1053 + OLED SSD1306.

Управление доступно через Serial Monitor и TCP-консоль по IP-адресу ESP32 на порту `2323`.

## Smart Display напрямую по Wi-Fi

Закройте PC Bridge. Радио и дисплей должны быть доступны друг другу в локальной сети.
При первом запуске радио ищет дисплей по UDP на `192.168.0.222:4210`.
После ответа оно очищает экран и загружает панель 480 x 320.
Касания получает последний отправитель команд, поэтому не запускайте два контроллера одновременно.

В Serial (115200) или TCP-консоли радио доступны команды

| Команда | Действие |
|---|---|
| `display status` | Адрес и состояние OFF, OFFLINE или ONLINE |
| `display ip 192.168.0.222` | Установить IPv4 дисплея |
| `display port 4210` | Установить порт дисплея |
| `display reload` | Перерисовать экран, например после быстрого сброса дисплея |
| `display off` | Отключить прямое управление перед запуском PC Bridge |
| `display on` | Включить прямое управление |
| `display stations`, `display files`, `display back` | Открыть список станций, файлов или вернуться на главный экран |
| `play last` | Включить последний трек SD с начала |

Адрес, порт и включение сохраняются в NVS. После изменения настроек подождите несколько секунд и проверьте `display status`.
Кнопка SD запускает с начала последний трек по номеру из NVS. Если номер не сохранён или отсутствует на карте, выбирается первый трек.
RADIO возвращает к выбранной станции. Стрелки переключают станции или треки.
LIST показывает по пять станций или файлов MP3/MIDI из корня карты. Стрелки листают страницы, касание строки запускает воспроизведение, BACK закрывает список.
CONNECT обновляется каждую секунду. Дисплей с поддержкой контроля связи показывает NO LINK через 3,5 секунды без обновлений.
PAUSE приглушает радио или приостанавливает файл. Ползунки регулируют громкость, бас и высокие частоты.
В этой версии подписи ограничены ASCII. Обложки и экран настроек пока доступны через PC Bridge.

Для проверки отключите дисплей во время воспроизведения и убедитесь, что звук продолжается.
Включите дисплей, проверьте восстановление панели, смену станции и синхронизацию громкости с командой `info`.

Для управления с компьютера можно использовать командер:

```text
https://github.com/abukarenko/RZERO_Control/releases/tag/v1.0.0
```

После подключения по COM-порту или TCP введите `help`, чтобы увидеть список доступных команд.

Основные возможности:
- радиостанции по `http://` и `https://`;
- чтение ICY metadata (`StreamTitle`);
- команды `meta`, `info`, `sd`, `per`;
- автоматический вывод новой песни в Serial, TCP-консоль и на OLED;
- вращающийся OLED-баннер со станцией, треком, URL и SD-треком;
- хранение 64 станций во flash;
- хранение 3 Wi-Fi аккаунтов во flash;
- ручное отключение и включение Wi-Fi;
- microSD-диагностика и воспроизведение MP3/MIDI;
- управление по Serial и TCP-порту `2323`;
- автозапуск станции №1 после загрузки;
- воспроизведение MP3 с SD-карты и MIDI через возможности VS1053.

## Железо

- ESP32-S3 Zero / ESP32-S3 dev board
- VS1053 MP3 decoder
- OLED SSD1306 128x64 I2C
- microSD на плате VS1053
- Serial Monitor: `115200`

Распиновка:

| Модуль | Сигнал | GPIO |
| --- | --- | --- |
| OLED | SDA | GPIO8 |
| OLED | SCL | GPIO9 |
| VS1053 | MISO | GPIO10 |
| VS1053 | MOSI / SI | GPIO11 |
| VS1053 | SCK | GPIO12 |
| VS1053 | XCS | GPIO7 |
| VS1053 | XDCS | GPIO6 |
| VS1053 | DREQ | GPIO5 |
| VS1053 | RST | GPIO4 |
| microSD на плате VS1053 | CS | GPIO13 |

microSD использует ту же SPI-шину, что и VS1053: `MISO GPIO10`, `MOSI GPIO11`, `SCK GPIO12`. Отдельно нужно подключить только `CS` microSD к `GPIO13`, плюс питание `3.3V` и общий `GND`.

## Wi-Fi

Прошивка хранит 3 Wi-Fi аккаунта во flash-памяти:

```text
ssid1 HomeWiFi
pass1 password1
ssid2 PhoneHotspot
pass2 password2
ssid3 WorkshopWiFi
pass3 password3
wifi
restart
```

При старте сначала пробуется последний успешный слот. Если он не подключился, прошивка пробует следующие.

Ручные команды:

```text
wifi
wifi stop
wifi start
ssid1
ssid1 HomeWiFi
pass1
pass1 myPassword
```

`wifi stop` выключает Wi-Fi и радио, но оставляет доступным SD-воспроизведение. Автоподключение не возобновляется до `wifi start` или перезагрузки.

Для локального стартового Wi-Fi можно скопировать:

```text
include/local_config.example.h -> include/local_config.h
```

`include/local_config.h` добавлен в `.gitignore` и не должен попадать в Git.

## HTTP, HTTPS и metadata

Поддерживаются URL:

```text
http://host[:port]/path
https://host[:port]/path
```

Для HTTPS используется `WiFiClientSecure` и `setInsecure()`. TLS-соединение используется, но сертификат сервера не проверяется. Для интернет-радио это практичный компромисс: многие радиопотоки работают проще, а строгая проверка сертификатов на маленькой плате часто мешает.

Текущие буферы:

```cpp
AUDIO_BUFFER_SIZE = 64 * 1024
networkBuffer = 2048
HTTPS RX/TX buffers = 4096 / 1024
```

Прошивка отправляет серверу:

```text
Icy-MetaData: 1
```

Если сервер возвращает заголовок `icy-metaint`, прошивка отделяет аудиоданные от metadata-блоков и ищет поле:

```text
StreamTitle='Artist - Song';
```

При смене песни автоматически выводится:

```text
meta=Artist - Song
```

Команда:

```text
meta
```

печатает текущие metadata:

```text
meta=<none>
```

или:

```text
meta=Artist - Song
```

Не все станции отдают metadata. Если звук есть, а `meta=<none>`, это может быть нормальным поведением потока.

## OLED

Строки OLED централизованы через `OLED_LINE_Y[]`:

```cpp
{0, 18, 27, 36}
```

Во время воспроизведения работает баннер, который каждые 2.5 секунды переключает полезную строку: станция, трек, URL или SD-файл.

## microSD, MP3 и MIDI

Команда:

```text
sd
```

показывает, смонтировалась ли карта, её тип, размер, `sd_cs=GPIO13` и до 32 MP3/MIDI файлов из корня карты.

Воспроизведение по имени или пути:

```text
mp3 music/test.mp3
midi music/test.mid
```

Воспроизведение по номеру из списка `sd`:

```text
play 1
playf 1
```

`play` и `playf` сейчас делают одно и то же: запускают SD-аудиофайл по номеру.

Навигация:

```text
next
prev
pause
resume
stop
per
per 0
per 1
```

Для SD `pause` останавливает чтение файла и `resume` продолжает с той же позиции. Для радио `pause` снижает громкость до 2, а `resume` возвращает прежнее значение. Команда `per` печатает процент SD-воспроизведения, `per 1` включает автоматический вывод прогресса, `per 0` выключает.

MIDI воспроизводится через realtime MIDI-плагин VS1053. Команда `miditest` запускает короткий тест нот.

## Радиостанции

Станции, 64 слота:

```text
set 1 American Roots : http://stream.americanrootsradio.com:3035/stream
set 2 NRJ HTTPS : https://streaming.nrjaudio.fm/ouvfydoarp52
set 3 http://stream.americanrootsradio.com:3035/stream : American Roots
stations
slot 1
slot 2
```

Прямой поток без сохранения:

```text
url http://149.3.104.166:8000/stream.ogg
url https://streaming.nrjaudio.fm/ouvfydoarp52
```

`next` и `prev` для радио переключают соседние сохранённые станции. Для SD они переключают соседние треки из списка.

## Управление по Serial и TCP

Serial работает на `115200`.

После подключения к Wi-Fi прошивка поднимает TCP-консоль:

```text
tcp_command_port=2323
```

К TCP-порту можно подключиться по IP ESP32 и порту `2323`. Команды такие же, как в Serial, а ответы дублируются в Serial и активного TCP-клиента.

## Команды

```text
help
info
meta
sd
mp3 <file.mp3|.mid>
midi <file.mid>
miditest
play <track number>
playf <track number>
cover <track number>
set <1..64> <name> : <url>
slot [1..64]
url <http(s)://url>
pause
resume
stop
next
prev
per
per 0
per 1
stations
wifi
wifi start
wifi stop
ssid1 <name>
pass1 <password>
volume <0..100>
volume +
volume -
vol <0..100>
bass <0..100>
bass +
bass -
treble <0..100>
treble +
treble -
debug 0
debug 1
restart
```

## Звук

```text
volume
volume 30
volume +
volume -

vol 30
vol +
vol -

bass
bass 40
bass +
bass -

treble
treble 50
treble +
treble -

debug 1
debug 0
```

При `debug 1` после изменения громкости или тембра выводится значение и регистр VS1053: `SCI_VOL` для громкости либо `SCI_BASS` для bass/treble. `debug 0` отключает этот вывод.

### Тембр VS1053

`treble 0` — ровная АЧХ, `treble 100` — подъём до +10.5 dB; точка действия выбрана 8 kHz.

В стандартном регистре `SCI_BASS` VS1053 нет отрицательного усиления баса: доступны только `0…+15 dB`. Поэтому `bass 0` — ровная АЧХ, а `bass 100` даёт +15 dB ниже 60 Hz.

## Пример `info`

```text
state=PLAYING
station=sd:music/test.mp3
name=test.mp3
artist=Unknown artist
url=<microSD>
vol=30
bass=0
trebl=50
per_auto=1
wifi=connected
wifi_slot=1
wifi_ssid=HomeWiFi
buffer=36000/65536
heap_free=123456
heap_min_free=100000
heap_max_alloc=90000
received=123456
played=120000
bitrate=128 kbps
https=no
icy_metaint=16000
meta=Artist - Song
sd=mounted
```

## С чем боролись

### HTTPS отличается от обычного HTTP

`WiFiClientSecure` работает тяжелее обычного `WiFiClient`: TLS-расшифровка даёт дополнительную нагрузку, а данные приходят менее ровными кусками.

Что сделано:

- добавлен отдельный `WiFiClientSecure` для HTTPS;
- включён `setInsecure()` для совместимости с радиопотоками;
- увеличен сетевой буфер чтения с 512 до 2048 байт;
- добавлены TLS-буферы `4096/1024`;
- аудиобуфер поднят до 64 KB.

### Metadata нельзя отправлять в VS1053

ICY metadata приходят внутри того же TCP/TLS-потока, что и звук. Если не отделить metadata строго по `icy-metaint`, служебный текст может попасть в аудиодекодер как будто это музыка. Это даёт цифровой мусор и щелчки.

Что сделано:

- запрашивается `Icy-MetaData: 1`;
- читается `icy-metaint` из HTTP-заголовков;
- аудиоданные и metadata-блоки разделяются;
- состояние metadata-парсера сбрасывается при новом подключении, чтобы не переносить “полублок” на следующую станцию.

### Формат потока тоже влияет

Проект тестируется с разными потоками: MP3, AAC, OGG, а также SD MP3/MIDI. VS1053 обычно наиболее предсказуемо работает с MP3, но конкретная стабильность зависит от битрейта, сервера, HTTPS и наличия metadata.

Пример HTTPS-потока:

```text
https://streaming.nrjaudio.fm/ouvfydoarp52
```

### Serial и переносы строк

Часть терминалов плохо показывает строки, если выводить только `\n`. Поэтому важный вывод делается построчно с `\r\n`.

### Громкость VS1053 не линейная

У VS1053 громкость задаётся не процентами, а ослаблением. Поэтому шкала `volume 0..100` пересчитывается так, чтобы `volume 30` было нормальной стартовой громкостью, а не почти тишиной.

## Сборка

Открыть папку в PlatformIO:

```text
C:\Users\basachka\Documents\PlatformIO\Projects\ESP_ZERO_RADIO_3
```

Окружение:

```text
esp32s3zero
```

Если нужен фиксированный COM-порт, скопировать:

```text
platformio.local.ini.example -> platformio.local.ini
```

и поменять `COM18` на свой порт.

Проверено: проект собирается через PlatformIO.
