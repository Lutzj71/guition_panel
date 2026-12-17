# guition_panel

Firmware panelu dotykowego **Guition JC4880P443C_I_W** (ESP32-P4 + ESP32-C6, 4,3", 480×800 pion, ST7701S,
GT911) do wypalarki laserowej sterowanej przez grblHAL na płycie Creality V4.2.7
(firmware płyty: `..\STM32F1xx`, obudowy: `..\laser_enclosure`).

Panel steruje maszyną po UART, wypala pliki G-code z karty SD i udostępnia stronę WWW po Wi-Fi.

## Stan (2026-12-17)

**Sprawdzone na sprzęcie:** wyświetlacz, dotyk, karta SD, Wi-Fi, łącze z grblHAL (raporty, przełącznik
sterowania, `$$` i zapis ustawień, `$X`, jog osi Y), aktualizacja firmware panelu i płyty po Wi-Fi,
zadanie z karty SD uruchomione na maszynie.

**Niesprawdzone na sprzęcie:** „Obrys”, miniatura, pauza i wznowienie, przerwanie zadania przez nadzór,
wznowienie przerwanego zadania, liczniki, wygaszanie ekranu, kopia i przywracanie ustawień, bazowanie
z krańcówkami, polaryzacja PWM lasera (`$16`), jog ciągły, strona ze statusem w trakcie zadania.

## Funkcje

**Przed startem** (okno „Uruchomić plik?”)
- granice wypalania, szacowany czas, liczba linii i miniatura z analizy pliku,
- przycisk „Obrys”: przejazd po prostokącie zadania z wyłączonym laserem (nie dla G91),
- ostrzeżenia: `$32` ≠ 1, `$22` bez bitu 0, korekty ≠ 100 %,
- plik z linią dłuższą niż 110 znaków jest odrzucany.

**W trakcie zadania**
- postęp, czas, który upłynął, i pozostały,
- korekty posuwu i mocy ±10 %, Pauza / Wznów, Stop,
- nadzór: alarm, brak raportów dłużej niż 1,5 s albo przejęcie sterowania przez komputer przerywają
  zadanie i wysyłają `!` i reset; po powrocie łącza panel wysyła `!`, reset i `M5`,
- pauza: grblHAL z `$63` bit 0 (domyślnie) sam gasi laser w Hold. Jeśli w pełnym Hold laser nadal świeci,
  pojawia się przycisk „Laser świeci w pauzie”.

**Po przerwie**
- punkt wznowienia zapisuje się w pamięci panelu przy pauzie, stopie i błędzie oraz co 15 s,
- na ekranie głównym pojawia się pasek „Przerwane zadanie” z przyciskiem „Wznów”: panel odtwarza stan
  modalny, jedzie na pozycję z wyłączonym laserem i dosyła resztę pliku; **ostatni odcinek może się
  wypalić dwa razy**.

**Pozostałe**
- ruch ręczny z przekątnymi, bazowanie, zerowanie XY, impuls testowy lasera,
- przełącznik zasilania głowicy (`M3 S0` / `M5`, przekaźnik na sygnale spindle enable),
- edycja ustawień grblHAL; kopia na kartę (`grbl_settings.txt`, poprzednia jako `.bak`) i przywracanie,
- liczniki: świecenie lasera, zasilanie głowicy, czas i liczba zadań (Ustawienia › Panel),
- wygaszanie ekranu po bezczynności (domyślnie 5 min, tylko w Idle i bez zadania).

## Strona WWW

Adres panelu pokazuje ekran Wi-Fi. **Serwer nie ma uwierzytelniania – tylko sieć domowa.**

`http://<IP>/` pozwala przesłać plik na kartę SD, zaktualizować firmware panelu i płyty oraz pokazuje
działającą wersję. W trakcie zadania zamiast tych opcji widać jego status (plik, postęp, czasy, pozycja,
posuw, moc, błędy). Dla zadania z komputera nie ma pliku, postępu ani czasów.

| Adres | Metoda | Działanie |
|---|---|---|
| `/upload/<nazwa>` | PUT | zapis pliku w katalogu głównym karty: `curl -T plik.nc http://<IP>/upload/plik.nc` |
| `/status` | GET | stan panelu i zadania (JSON) |
| `/log` | GET | log panelu od startu (bufor 32 KB) |
| `/ota` | POST | firmware panelu |
| `/board` | POST | firmware płyty |
| `/board/status` | GET | postęp aktualizacji płyty i jej wersja (JSON) |

## Połączenie z płytą Creality

| Panel (CN2, MX1.25 4P) | Płyta Creality (złącze LCD) |
|---|---|
| TX0 (GPIO37) | pin 4: RX USART3 = PB11 |
| RX0 (GPIO38) | pin 3: TX USART3 = PB10 |
| GND | pin 9: GND |
| VIN 5 V | pin 10: 5 V – **tylko gdy panel nie jest zasilany z USB-C** |

Po stronie grblHAL: `MPG_ENABLE=2`, USART3, 115200. Sterowanie przełącza znak `0x8B` (przycisk w nagłówku).
Piny 5 V na JP1 są wyjściem, nie wejściem – zasilaj panel tylko przez CN2 albo USB-C.

Bez krańcówek trzeba wyłączyć bazowanie (`$22` bit 0), inaczej `$X` zwraca `error:46`.
**Po zamontowaniu krańcówek włącz je z powrotem** (fabrycznie `$22=13`).

## Budowanie i wgrywanie

Wymaga ESP-IDF ≥ 5.4.2 (używane 5.5.6). Na Windows skrypt `tools\idf-build.ps1` ustawia środowisko
i buduje z kopii źródeł w `C:\gp` (przy długiej ścieżce projektu komponent `esp_hosted` nie rozpakowuje
się z powodu limitu MAX_PATH). Wyniki są w `C:\gp\build`. Ścieżki instalacji ESP-IDF opisuje nagłówek
skryptu.

```
powershell -ExecutionPolicy Bypass -File tools\idf-build.ps1 -Cmd build
powershell -ExecutionPolicy Bypass -File tools\idf-build.ps1 -Cmd ota -Ip <adres panelu>
powershell -ExecutionPolicy Bypass -File tools\idf-build.ps1 -Cmd flash -Port COMx
```

- **Zwykle wgrywaj przez Wi-Fi** (`ota` albo strona WWW). Panel odmawia w trakcie zadania. Nowy obraz
  potwierdza się po 20 s pracy; restart wcześniej przywraca poprzedni. Na czas zapisu podświetlenie gaśnie.
- **USB** jest potrzebne przy pierwszym wgraniu i po zmianie `partitions.csv`. Port COM istnieje tylko
  w trybie BOOT i po wgraniu znika.
- Po zmianie `sdkconfig.defaults` usuń `C:\gp\sdkconfig`.

### Aktualizacja firmware płyty

Strona WWW, sekcja „Aktualizacja firmware płyty”. Panel wysyła plik przez YMODEM na kartę SD płyty i restartuje
ją, a bootloader Creality wgrywa plik (ok. 20 s na 211 KB). Płyta musi być w Idle – w Alarmie najpierw `$H`
lub `$X`. Protokół: `..\STM32F1xx\docs\panel_board_update.md`.

### Wi-Fi: firmware ESP32-C6

Układ C6 na płycie bywa dostarczany z ESP-Hosted 2.3.0, z którym Wi-Fi łączy i rozłącza się w pętli.
Działa 2.12.9, wgrana przez UART0 C6 na złączu JP1 (procedura:
[README ultramcu](https://github.com/ultramcu/guition-jc4880p443c-i-w), sekcja 1). **Przed flashowaniem C6
zatrzymaj P4**, bo resetuje C6 przez GPIO54. Komunikat `major version mismatch` w logu nie przeszkadza
w pracy.

## Rozwiązywanie problemów

| Objaw | Co sprawdzić |
|---|---|
| Czarny ekran po zmianach w sterowniku | ręczna tablica init ST7701S w `board.c`; `esp_lcd_st7701` z rejestru tu nie działa |
| Brak raportów z płyty | TX/RX na krzyż, wspólna masa, `MPG_ENABLE=2` |
| Przekłamane znaki w raportach | wspólna masa, prowadzenie przewodów, rezystory szeregowe 100–220 Ω |
| Kilka `error:78` po starcie panelu | nieszkodliwe – płyta odpowiada na log rozruchowy panelu |
| Alarm 11 po starcie płyty | `$22=13`: wykonaj bazowanie (`$H`) |
| `ldo: voltage value 0` przy montowaniu SD | kosmetyczne |

Logi czytaj przez `curl http://<IP>/log`. Adresy z paniki dekoduje
`riscv32-esp-elf-addr2line -pfiaC -e C:\gp\build\guition_panel.elf <adres>`.

## Kod (`main/`)

| Plik | Zawartość |
|---|---|
| `board.c` | wyświetlacz, dotyk, podświetlenie |
| `grbl_link.c` | UART do grblHAL: odpytywanie, parser raportów, znaki czasu rzeczywistego, tryb surowy |
| `gcode_scan.c` | parser stanu modalnego, analiza pliku i miniatura |
| `gcode_stream.c` | strumieniowanie (*character counting*, okno 120 B), czas, nadzór, wznawianie |
| `board_update.c` | aktualizacja płyty przez YMODEM |
| `settings.c`, `settings_backup.c` | ustawienia `$$`, kopia na kartę |
| `stats.c`, `sdcard.c`, `wifi_mgr.c`, `log_buf.c` | liczniki, karta SD, Wi-Fi, bufor logu |
| `http_upload.c`, `web/` | serwer i strona WWW |
| `ui*.c` | ekrany: Główny, Ruch, Praca, Ustawienia, Alarm, Pliki, Wi-Fi |

Karta SD: FAT, długie nazwy, podkatalogi (ścieżka do 127 znaków, nazwa wpisu do 63); rozszerzenia
`.nc .gcode .gc .ngc .tap .txt`.

Makieta ekranów: https://claude.ai/artifact/QaSk7QgnDGDfL8GGXo8aZG

## Źródła pinów

[ultramcu/guition-jc4880p443c-i-w](https://github.com/ultramcu/guition-jc4880p443c-i-w) oraz
[seobaeksol/JC4880P443C_I_W](https://github.com/seobaeksol/JC4880P443C_I_W) (opisy społecznościowe, nie
dokumentacja producenta). Czcionka: Montserrat Medium (SIL OFL 1.1), osadzona w firmware.
