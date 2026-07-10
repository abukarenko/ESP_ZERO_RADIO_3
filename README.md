# ESP_ZERO_RADIO_3

Доработанная версия интернет-радио на ESP32-S3 Zero + VS1053 + OLED SSD1306.

управляется через компорт и TCP Ipaddress : 2323 

можно использовать командер https://github.com/abukarenko/RZERO_Control/releases/tag/v1.0.0

подключитесь по com порту и введите help выведет подсказку что можно делать

некоторые возможности железяки:
- радиостанции по `http://` и `https://`;
- чтение ICY metadata (`StreamTitle`);
- команда `meta`;
- автоматический вывод новой песни в Serial и на OLED;
- хранение 64 станций во flash;
- хранение 3 Wi-Fi аккаунтов во flash;
- автозапуск станции №1 после загрузки.
- играет MP3 файлы с sd карты может играть и midi файлы, но косо, соответственно возможностям VS1053 

## Железо

- ESP32-S3 Zero / ESP32-S3 dev board
- VS1053 MP3 decoder
- OLED SSD1306 128x64 I2C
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

Для локального стартового Wi-Fi можно скопировать:

```text
include/local_config.example.h -> include/local_config.h
```

`include/local_config.h` добавлен в `.gitignore` и не должен попадать в Git.

## HTTP и HTTPS

Поддерживаются URL:

```text
http://host[:port]/path
https://host[:port]/path
```

Для HTTPS используется `WiFiClientSecure` и `setInsecure()`. Это значит, что TLS-соединение используется, но сертификат сервера не проверяется. Для интернет-радио это практичный компромисс: многие радиопотоки работают проще, а строгая проверка сертификатов на маленькой плате часто мешает.

Текущие буферы:

```cpp
AUDIO_BUFFER_SIZE = 49152
networkBuffer = 2048
HTTPS RX/TX buffers = 4096 / 1024
```

Эти значения подобраны после тестов HTTPS-потоков: 16 KB и 32 KB аудиобуфера уменьшали заикания, но редкие артефакты ещё проскакивали. 48 KB аудиобуфера плюс увеличенный сетевой/TLS-буфер дали заметно более стабильное воспроизведение.

## Metadata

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

Эта же строка показывается на OLED. При запуске новой станции выводится:

```text
station_changed=Station Name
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

## Команды Serial

```text
help
info
meta
sd
wifi
stations
set
```

microSD:

```text
sd
```

Команда показывает, смонтировалась ли карта, её тип, размер и до 32 файлов из корня карты.

Станции, 64 слота:

```text
set 1 American Roots : http://stream.americanrootsradio.com:3035/stream
set 2 NRJ HTTPS : https://streaming.nrjaudio.fm/ouvfydoarp52
set 3 http://stream.americanrootsradio.com:3035/stream : American Roots
```

Проигрывание:

```text
play 1
mp3 music/test.mp3
slot 1
slot 2
url http://149.3.104.166:8000/stream.ogg
url https://streaming.nrjaudio.fm/ouvfydoarp52
pause
resume
stop
restart
```

`play <номер>` запускает MP3 из списка microSD. `slot <номер>` запускает сохранённую радиостанцию, а `url <адрес>` — поток без сохранения. При SD `pause` останавливает файл и `resume` продолжает его с того же места. При радио `pause` снижает громкость до 2, а `resume` возвращает прежнее значение.

Звук:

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

Wi-Fi:

```text
wifi
ssid1
ssid1 HomeWiFi
pass1
pass1 myPassword
```

## Пример `info`

```text
state=PLAYING
station=1
name=American Roots
url=http://stream.americanrootsradio.com:3035/stream
vol=30
bass=0
trebl=50
wifi_slot=1
wifi_ssid=HomeWiFi
buffer=36000/49152
received=123456
played=120000
https=no
icy_metaint=16000
meta=Artist - Song
```

## С чем боролись

### HTTPS отличается от обычного HTTP

`WiFiClientSecure` работает тяжелее обычного `WiFiClient`: TLS-расшифровка даёт дополнительную нагрузку, а данные приходят менее ровными кусками. Из-за этого при переходе на HTTPS появились заикания и редкие артефакты.

Что сделано:

- добавлен отдельный `WiFiClientSecure` для HTTPS;
- включён `setInsecure()` для совместимости с радиопотоками;
- увеличен сетевой буфер чтения с 512 до 2048 байт;
- добавлены TLS-буферы `4096/1024`.

### Аудиобуфер оказался маловат

На версии с 16 KB буфера поток мог не успевать подкармливать VS1053. После увеличения до 32 KB заикания стали меньше, но редкие артефакты оставались. Сейчас используется 48 KB.

### Metadata нельзя отправлять в VS1053

ICY metadata приходят внутри того же TCP/TLS-потока, что и звук. Если не отделить metadata строго по `icy-metaint`, служебный текст может попасть в аудиодекодер как будто это музыка. Это даёт цифровой мусор и щелчки.

Что сделано:

- запрашивается `Icy-MetaData: 1`;
- читается `icy-metaint` из HTTP-заголовков;
- аудиоданные и metadata-блоки разделяются;
- состояние metadata-парсера сбрасывается при новом подключении, чтобы не переносить “полублок” на следующую станцию.

### Формат потока тоже влияет

Проект тестируется с разными потоками: MP3, AAC, OGG. VS1053 обычно наиболее предсказуемо работает с MP3, но конкретная стабильность зависит от битрейта, сервера, HTTPS и наличия metadata.

Пример HTTPS-потока, который играл почти без искажений на текущих буферах:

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
