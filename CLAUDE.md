# guition_panel – kontekst projektu

Firmware panelu dotykowego do wypalarki laserowej (stan na 2026-11-17). Część większego projektu:

- płyta: `..\STM32F1xx` (Creality V4.2.7, STM32F103RET6, grblHAL; repo Lutzj71/STM32F1xx, gałąź `creality-v427-laser`)
- obudowy: `..\laser_enclosure` (OpenSCAD, profil 2040; repo Lutzj71/laser_enclosure)
- ten folder: ESP-IDF dla panelu **Guition JC4880P443C_I_W** (ESP32-P4 + ESP32-C6, 4,3", 480×800 pion, ST7701S, GT911)

Użytkownik mówi po polsku – odpowiadaj po polsku. Foldery Panlee, Panlee_v3, LVGL_experiment nie mają
z tym projektem nic wspólnego (wcześniej błędnie zakładano panel Smart Panlee 3,5").

## Budowanie i wgrywanie (Windows)

`idf.py` nie ma w PATH. ESP-IDF 5.5.6 zainstalowany przez Espressif Installation Manager: źródła
`C:\esphome-idf\v5.5.6\esp-idf`, narzędzia i venv Pythona `C:\Espressif\tools` (`python\v5.5.6\venv`).
Systemowy Python 3.12 (`%LOCALAPPDATA%\Programs\Python\Python312`) ma esptool; `python` w PATH to alias
Sklepu – używaj pełnej ścieżki albo `py -3.12`.
Skrypt `tools\idf-build.ps1` ustawia środowisko i buduje z **kopii w `C:\gp`** (krótka ścieżka):

```
powershell -ExecutionPolicy Bypass -File tools\idf-build.ps1 -Cmd build
powershell -ExecutionPolicy Bypass -File tools\idf-build.ps1 -Cmd flash -Port COM12
```

Dlaczego kopia: `esp_hosted` ma zagnieżdżone katalogi testowe, a przy ścieżce projektu
`Documents\PlatformIO\...` rozpakowanie kończy się `WinError 206` (MAX_PATH; długie ścieżki wyłączone,
brak admina). Wyniki builda są w `C:\gp\build`, nie w repo. Wymagana zmienna `ESP_IDF_VERSION=5.5`
(inaczej Kconfig `esp_wifi_remote` pomija opcje `CONFIG_WIFI_RMT_*`). Po zmianie `sdkconfig.defaults`
usuń `C:\gp\sdkconfig`, bo wygenerowany plik ma pierwszeństwo.

**Port COM panelu istnieje tylko w trybie BOOT** (ustalone 2026-12-11): złącza USB-C idą do USB OTG, port
wystawia ROM; działający firmware nie ma portu USB (konsola USB-Serial-JTAG nie jest wyprowadzona).
Do flashowania przez USB użytkownik przełącza panel w BOOT (widziano COM12, COM15, COM16), po wgraniu port
znika. **Logi czytaj przez Wi-Fi: `curl http://<adres>/log`** (bufor 32 KB od startu, `log_buf.c`).
Panic dekoduj `riscv32-esp-elf-addr2line -pfiaC -e C:\gp\build\guition_panel.elf <adres>`.

Tablica partycji `partitions.csv` (od 2026-12-11): dwie partycje OTA po 4 MB (`ota_0` @0x20000, `ota_1`),
NVS pod starym adresem 0x9000. Zmiana tablicy wymaga wgrania przez USB (`-Cmd flash`), potem OTA po Wi-Fi:

```
powershell -ExecutionPolicy Bypass -File tools\idf-build.ps1 -Cmd ota -Ip <adres panelu>
```

albo strona `http://<adres>/` (formularz „Aktualizacja firmware panelu”, pokazuje działającą wersję i partycję).
`POST /ota` sprawdza nazwę projektu w obrazie, odmawia w trakcie zadania. Rollback włączony: nowy obraz
potwierdza się po 20 s pracy (`main.c`), restart wcześniej = powrót do poprzedniego. OTA sprawdzone 2026-12-11
(ok. 23 s na 1,4 MB). Podczas zapisu flasha obraz DSI miga (cache wyłączony, przerwanie DSI czeka), więc
na czas OTA podświetlenie jest gaszone. **Nie włączać `CONFIG_LCD_DSI_ISR_CACHE_SAFE`** – wymaga callbacku
w IRAM, którego esp_lvgl_port dla DSI nie ma; ekran rysuje wtedy tylko pierwszą porcję (górne ~12%).

**Aktualizacja firmware płyty z panelu** (od 2026-12-11, `board_update.c`; sprawdzona 2026-12-16: 3 udane próby, 211 KB w ok. 20 s, restart płyty ok. 12 s): strona
`http://<adres>/`, sekcja „Aktualizacja firmware płyty”. Panel wysyła plik YMODEM na kartę SD płyty, wysyła
`$REBOOT`, a bootloader Creality wgrywa plik. Protokół: `..\STM32F1xx\docs\panel_board_update.md`.
Na czas YMODEM łącze przechodzi w tryb surowy (`grbl_raw_*`): bez odpytywania, `grbl_send_*` nic nie wysyła.
W trybie surowym log (`/log`) pokazuje `raw tx` i `raw rx +N ms` (diagnostyka YMODEM). Wymaga płyty z poprawką
kierującą YMODEM na USART3 w trybie MPG (repo płyty: `patches/grbl-mpg-rt-handler.patch`) i stanu Idle –
w Alarmie panel odmawia z komunikatem „wykonaj $H lub $X”.

**Funkcje pracy z zadaniem (od 2026-12-16; na sprzęcie sprawdzone „Obrys”, miniatura i wygaszanie ekranu):**
- `gcode_scan.c`: parser stanu modalnego G-code i analiza pliku w tle (granice wypalania, czas, linie, miniatura
  256×256). Okno „Uruchomić plik?” pokazuje je, ma przycisk „Obrys” (jog po prostokącie, laser wyłączony; nie dla G91)
  i ostrzeżenia (`$32`≠1, `$22` bez bitu 0, korekty ≠100%); plik z linią >110 znaków jest odrzucany.
- `gcode_stream.c`: czas i ETA (z tempa, wstępnie z analizy), nadzór w trakcie zadania – alarm, brak raportów
  >1,5 s albo przejęcie MPG przez komputer przerywają zadanie i wysyłają `!` + reset (po powrocie łącza `!`, reset, `M5`).
  Pauza: `$63` bit 0 (domyślnie włączony) gasi laser w Hold, więc panel **nie wysyła 0x9E** automatycznie (to przełącznik);
  przycisk „Laser świeci w pauzie” pojawia się tylko, gdy w pełnym Hold nadal `A:S` i S>0.
- Wznowienie po przerwie: punkt zapisany w NVS (`gp_job`) przy pauzie/stopie/błędzie i co 15 s; linia = ostatnie
  potwierdzone minus nie wykonane bloki planera (pole `Bf:` raportu, `bf_used`). Wznowienie odtwarza stan modalny z
  początku pliku, jedzie na pozycję z wyłączonym laserem i dosyła resztę; ostatni odcinek może wypalić się dwa razy.
- `stats.c`: liczniki (laser świeci, głowica zasilona, czas zadań, liczba zadań) w NVS `gp_stat`, Ustawienia › Panel.
- Wygaszanie ekranu (NVS `gp_ui`, domyślnie 5 min, tylko gdy maszyna w Idle i bez zadania), Ustawienia › Panel.

## Ustalenia

- ESP-IDF ≥ 5.4.2 (zalecane 5.5), cel `esp32p4`, układ rev v1.3 (`CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`).
- LVGL 8.4 + esp_lvgl_port; dotyk GT911; Wi-Fi przez ESP32-C6 (esp_wifi_remote / ESP-Hosted).
- Wyświetlacz: ręczna tablica init ST7701S (komponent `esp_lcd_st7701` z rejestru daje czarny ekran) – działa.
- Polskie znaki: Montserrat Medium (SIL OFL) osadzony w firmware, TinyTTF; ikony z wbudowanej czcionki LVGL.
  **`cache_size` w `lv_tiny_ttf_create_data_ex` (LVGL 8.4) jest w BAJTACH**, średnio px² na glif – mała
  wartość daje tablicę haszującą o rozmiarze 0 i crash w `lv_lru_get`. `mk_font` liczy glify × px².
- Łącze z płytą: UART0 na CN2 (GPIO37 TX, GPIO38 RX) ↔ USART3 płyty Creality (PB10/PB11), 115200;
  grblHAL z `MPG_ENABLE=2`, przełączanie znakiem 0x8B (przełącza, nie ustawia).
- Ekrany: Główny, Ruch, Praca, Ustawienia (+edycja), Alarm, Pliki (karta SD, podkatalogi), Wi-Fi.
  Makieta: https://claude.ai/artifact/QaSk7QgnDGDfL8GGXo8aZG
- Ustawienia maszyny (`$$`) są w flashu płyty (0x0803F000), nie w panelu. Ustawienia > Panel ma kopię na kartę
  (`settings_backup.c`: `$I` jako komentarze + `$$` do `grbl_settings.txt`, poprzednia → `.bak`) i przywracanie
  (najpierw `$$`, wysyła tylko różnice, po jednej linii z czekaniem na ok; potwierdzenie drugim dotknięciem).
  Sprawdzone na sprzęcie (2026-12-17).
- Strumieniowanie G-code z karty SD metodą character counting (okno 120 B); ścieżka pliku względem karty
  (do 127 znaków, nazwa wpisu do 63). Upload przez HTTP po Wi-Fi tylko do katalogu głównego
  (bez uwierzytelniania – tylko sieć domowa).
- Piny: LCD reset GPIO5, podświetlenie GPIO23, I2C SDA7/SCL8, dotyk RST22/INT21 (adres 0x5D), SDMMC slot 0
  (CLK43, CMD44, D0–D3 = 39–42, zasilanie z LDO VO4), SDIO do C6 (CLK18, CMD19, D0–D3 = 14–17, reset C6 = GPIO54).
  Źródła społecznościowe (ultramcu/guition-jc4880p443c-i-w, seobaeksol/JC4880P443C_I_W), nie producenta.
- Zadanie `sys_evt` ma stos 4096 B (`CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE`); domyślne 2304 B nie
  wystarczało dla handlera Wi-Fi (przepełnienie → pętla restartów).
- GT911: sterownik musi dostać `driver_data` z adresem (`esp_lcd_touch_io_gt911_config_t`), inaczej pomija
  sekwencję wyboru adresu i odczyt konfiguracji się nie udaje.

## Stan

Zbudowane (ESP-IDF 5.5.6) i uruchomione na sprzęcie. **Sprawdzone na panelu:** wyświetlacz, dotyk
(`mirror_y=0`), UI bez restartów, karta SD (FAT) z nawigacją po podkatalogach, start zadania z listy
reaguje (bez maszyny), wykrywanie wyjęcia/włożenia karty SD (nadzór co 2 s), Wi-Fi.

**Łącze z grblHAL – sprawdzone 2026-11-18** (płyta z samym silnikiem Y, bez krańcówek): raporty stanu,
przełącznik sterowania (MPG), odczyt `$$` i zapis ustawień, `$X`, jog (silnik Y się kręci).
- Połączenie: panel CN2 TX0→PB11 (pin 4 złącza LCD płyty), RX0→PB10 (pin 3), GND→pin 9; 5V z płyty
  (pin 10) tylko bez USB-C z komputera.
- grblHAL odpowiada na USART3 także poza MPG: raporty na `?`, `$`-komendy, zwykłe linie → `error:78`.
  Pole `MPG:` jest tylko w raporcie po zmianie trybu albo w pełnym (0x87) – panel wysyła 0x87, dopóki stan
  nieznany. `error:78` ×~10 przy starcie panelu to płyta odpowiadająca na log bootloadera P4 (nieszkodliwe).
- Płyta: wejścia E-stop/hold/start (PB15/13/12) są na złączu LCD zajętym przez panel → wyłączone
  (`CONTROL_ENABLE=0`, repo płyty 3b7901b). Przy `HOMING_INIT_LOCK` `$X` po zimnym starcie zawsze daje
  `error:46` – bez krańcówek trzeba wyłączyć bazowanie (`$22` bit 0; fabrycznie `$22=13`, **przywrócić po
  montażu krańcówek**). Bez krańcówek `Pn:XYZP`. Od 2026-12-16 użytkownik zostawił `$22=1` (domyślne w
  platformio.ini płyty, commit 39a7499): płyta startuje w Idle; przy `$22=13` stoi w Alarmie 11 do `$H`.
- Ekran Alarm ma przełącznik sterowania i wejście do Ustawień (inaczej z alarmu nie dało się wyjść).

**Niesprawdzone:**
- Pauza i wznowienie, nadzór, wznowienie po przerwie, liczniki, bazowanie z krańcówkami. (Zadanie z karty
  uruchomione na maszynie i polaryzacja PWM `$16` sprawdzone 2026-12-17.)
- Laser (płytka laser_ctrl, opis `..\STM32F1xx\docs\laser_ctrl.md` i `panel_laser_ctrl.md`): PWM na BL_T OUT
  (PB1, od 2026-12-11; PB0 wolny) przez bufor 5 V, `$16=0`; przekaźnik zasilania głowicy na wyjściu NOZ (PA1) = **spindle enable**
  (od commitu płyty add1c7b, 2026-12-10; wcześniejsze `M64 P0`/`M65 P0` już nie działa). Przełącznik
  „Zasilanie” na ekranie głównym wysyła `M3 S0`/`M5`, stan bierze z pola `A:` raportu. Wiersz lasera:
  „Głowica zasilona” (A:S, S=0) / „Laser włączony” (A:S, S>0). Impuls testowy czeka 50 ms na przekaźnik.
- Wi-Fi: **działa** (2026-11-18) – C6 zaktualizowany do 2.12.9 przez UART0 na złączu JP1 (`C6_U0RXD`/
  `C6_U0TXD`/GND z konwertera 3,3 V, `C6_IO9` do masy + reset `C6_CHIP_PU`; **przed flashowaniem C6
  zatrzymać P4**, bo resetuje C6 przez GPIO54; obraz z esphome.github.io/esp-hosted-firmware pod 0x10000,
  potem `erase_region 0xd000 0x2000`; README ultramcu, sekcja 1). Host ma esp_hosted 3.1.0, log zgłasza
  `major version mismatch`, ale połączenie i HTTP działają stabilnie. Przy zrywaniu: przypiąć esp_hosted
  2.12.x albo wgrać C6 firmware 3.x. Oszczędzanie energii wyłączone (`WIFI_PS_NONE`) – z modem sleep
  ping ~200 ms i straty.
- Jog ciągły, opisy kodów ALARM:n w `ui_alarm.c` (spisane z pamięci).
- UART0 współdzielony z konsolą/flashowaniem (logi na USB-Serial-JTAG).
- Ostrzeżenie `ldo: voltage value 0` przy montowaniu SD jest kosmetyczne (karta działa).

Szczegółowa lista kontrolna pierwszego uruchomienia: README.md.
