# Offene Punkte (Board-Test JC8012P4, 2026-11-28)

Firmware: Fork-`main` 5d51d0f (vendored AgIsoStack), Board Guition JC8012P4 (10,1"),
Steuergerät NAME 0xa00a80008b9ffed0, SA 140, VT-Version 6.

## 1. Touch-Task-Stack läuft über bei Maskenwechsel per Button – behoben (Branch `fix/touch-task-stack`)

- Symptom: "Go To DataMask_M1/M2" → `Guru Meditation Error: Core 0 panic'ed (Stack protection fault)` in Task `gsl3680`.
- Ursache: `on_touch_released()` führt das On-Key-Release-Makro (Change Active Mask) über
  `process_macro()` direkt in der Touch-Task aus. `VirtualTerminalServer::process_connection_dependent_messages()`
  hat allein ~6,9 KB Stack-Frame, die Touch-Task hatte 4 KB. `gt911` (Waveshare) ist identisch gebaut.
- Fix: `touch::TASK_STACK_SIZE = 16384` in `main/touch.hpp`, für `gsl3680` und `gt911`. Auf dem JC8012P4 geflasht,
  seitdem kein Absturz.
- Später sauberer: Makros nicht in der Touch-Task, sondern im VT-Update-Thread ausführen.

## 2. Neuer Pool wird ignoriert, VT lädt den alten gespeicherten Pool – später

- Symptom: Auf dem Steuergerät ist ein anderer Pool, das VT zeigt aber weiter den alten. Die Version
  (Store Version / Versionslabel) scheint ignoriert zu werden.
- Log-Ablauf (gekürzt):
  ```
  I (17289) vt_view: Object pool loaded: client=0xa00a80008b9ffed0 bytes=0      <- Load Version aus dem Speicher
  I (17559) isovt: Active working set changed to 0xa00a80008b9ffed0 (SA 140)
  W (17748) [VT Server]: Ignoring retransmitted object pool data from client 140 because its object pool is already active.
  W (17794) [VT Server]: Client 140 retransmitted an already active object pool. Re-sending the successful end-of-pool response.
  ```
- Beobachtung: Das Steuergerät überträgt seinen Pool nach dem Load Version erneut, der Server verwirft
  die Daten (`isobus_virtual_terminal_server.cpp:543`) und bestätigt das End of Object Pool trotzdem
  (`:733`). Damit bleibt der alte Pool aktiv.
- **Ursache gefunden (2026-11-28, VT-Fehler):** Das Steuergerät hat nachweislich den DIDO-Pool in `/data`
  (SHA-256 da06c37d9b6c…). Ablauf im Log:
  ```
  W (110150) can: Machine ECU SA 140 inactive for 5 seconds; hiding its working set
  I (110182) isovt: Hiding inactive working set ... without deleting its cached pool
  W (169483) [VT Server]: Ignoring retransmitted object pool data from client 140 because its object pool is already active.
  W (169663) [VT Server]: Client 140 retransmitted an already active object pool. Re-sending the successful end-of-pool response.
  I (169998) pool_store: Stored 22986 object-pool bytes in /spiffs/8b9ffed0_4c4f4745414332.iop
  ```
  `4c4f4745414332` = "LOGEAC2" (DIDO-Label), aber 22986 Bytes = alter Workspace-Pool.
  1. Steuergerät startet neu → espVT behält das Working Set samt Pool im RAM (lokale Änderung).
  2. Steuergerät kommt mit neuem Pool zurück → altes Working Set wird weiterverwendet, Pool gilt als aktiv.
  3. Neue Übertragung wird als "Wiederholung" verworfen, End of Object Pool trotzdem positiv beantwortet
     (lokale Änderung im vendored Stack, `:543`/`:733`).
  4. Store Version "LOGEAC2" speichert den alten Pool unter dem neuen Label → Speicher vergiftet.
  - "Alle Pools löschen" leert nur SPIFFS, nicht das Working Set im RAM.
  - Workaround: Pools löschen, dann VT sofort neu starten.
  - Fix: Bei Neuanmeldung des Steuergeräts (Working Set Maintenance mit Initiating-Bit) bzw. neuer
    Übertragung nach Get Memory den gecachten Pool verwerfen; eine neue Übertragung nie ignorieren und
    trotzdem bestätigen. Mit dem AgIsoStack-Submodule (ohne lokale Änderungen) gegenprüfen.
- Frühere Vermutung (widerlegt, Steuergerät hat den richtigen Pool):
  - Das Steuergerät (logiBUS `App_VTClient.c`) bildet das Label als `"LOG" + CRC16(.iop)` und nimmt die
    **alphabetisch erste** `*.iop` in `/data` (`FindPoolFile()`).
  - Erwartete Labels: Workspace (alt, 22986 Bytes) = `LOGB2B8`, Workspace_DIDO (1529 Bytes) = `LOGEAC2`.
  - Angezeigt wird der Workspace-Pool (Button_A1/L1, SoftKey_F1–F12). Der DIDO-Pool hätte Button_I01–I08,
    Button_Q01–Q12. Auch nach "alle Pools löschen" am VT kommt er per neuer Übertragung → das Steuergerät
    schickt den alten Pool. Prüfen: Inhalt von `/data` auf dem Steuergerät und dessen Konsole
    (`VT  **resulting Pool Label *** (LOG....)`, `Found N object pools`).
  - Offen bleibt: warum überträgt das Steuergerät den Pool nach dem End of Object Pool ein zweites Mal,
    und ist das Verwerfen (`:543`/`:733`) richtig?
- Zu klären:
  - Welches Versionslabel schickt das Steuergerät bei Get Versions / Load Version, und hat der neue
    Pool ein anderes Label? Gleiches Label mit anderem Inhalt → VT lädt zu Recht den alten Stand.
  - Die Logik "already active → ignorieren" ist eine lokale espVT-Änderung im vendored Stack
    (prüfen, ob es sie upstream gibt). Eine Übertragung nach einem aktiven Pool ist laut ISO 11783-6
    eine gültige Pool-Aktualisierung und darf nicht verworfen werden.
  - Verhalten mit dem AgIsoStack-Submodule (`trial/agisostack-submodule`) gegenprüfen.
  - CAN-Mitschnitt (candump) von Get Versions / Load Version / Object Pool Transfer.

## 3. Display startet auf Polnisch, schaltet erst dann auf Deutsch – behoben (Branch `fix/default-language`)

- Symptom: Nach dem Booten erscheinen die UI-Texte zuerst polnisch, danach deutsch.
- Im Log sichtbar: im einen Boot `vt_view: ISOBUS VT i przypisania AUX-N gotowe` bzw.
  `Przetwarzanie puli obiektów ISOBUS` (polnisch), in einem anderen `ISOBUS-VT und AUX-N-Zuordnung bereit`.
- Vermutung: `ui_text` nutzt bis zum Laden der gespeicherten `TerminalSettings` (Sprache) eine
  polnische Vorgabe, oder die Sprache wird erst mit dem Start des VT / der Sprachmeldung gesetzt.
  Prüfen: Reihenfolge in `app_main.cpp` (Status-View vor dem Laden der Settings?) und Default-Sprache in
  `ui_text.hpp` / `vt_scene_renderer.cpp`.

- Nachtrag: Jedes Flashen des gemergten Images (`delivery/…bin` ab 0x0) setzt die Einstellungen zurück. Das Image
  reicht bis 0x240000 und enthält über dem NVS (0x9000–0xF000) nur 0xFF, löscht also Sprache und
  `TerminalSettings`; die Vorgabe ist Polnisch. Für Entwicklungs-Flashes nur Bootloader, Partitionstabelle und
  App schreiben (`idf.py flash` bzw. `@flash_args`). Prüfen, ob das gemergte Image NVS aussparen soll
  (z. B. zwei Dateien oder Hinweis in README), und ob die Vorgabesprache Englisch sein sollte.

- Stand 2026-11-30: weiterhin offen. Der JC8012P4 am AEF-Teststand startet nach wie vor auf Polnisch.

- Behoben 2026-12-03, zwei Ursachen:
  1. Die gespeicherten Einstellungen wurden erst in `start_local_ui()` geladen, nach dem ersten Statustext.
     Jetzt lädt `isovt::load_settings()` sie direkt nach dem NVS-Start in `app_main.cpp`.
  2. Ohne gespeicherte Sprache (erster Start, NVS gelöscht) galt fest Polnisch. Neu ist die Kconfig-Auswahl
     `ISOVT_DEFAULT_LANGUAGE` (Vorgabe weiter Polnisch); der Fork setzt in `sdkconfig.defaults` Deutsch.

## 4a. Display blitzt alle paar Sekunden kurz auf (JC8012P4) – behoben

- Symptom: kurzer Lichtblitz, Inhalt nicht erkennbar, alle paar Sekunden, während ein Working Set angezeigt wird.
- Im Log keine Warnung (kein "DPI frame completion timed out", kein "PPA rotation failed").
- Zu klären: Farbe des Blitzes (weiß, schwarz, alter Bildinhalt?), Takt (1 s wie Zahlenwert/VT-Status, 5 s wie
  GNSS-Speed-TX?), auch ohne Bus? Kandidaten: jede Neuzeichnung des ganzen Bilds (Zahlenwert ändert sich jede
  Sekunde) und das Umschalten der DPI-Framebuffer in `lcd_backend_dsi.cpp::present()`; DPI-Takt wird von
  70 auf 80 MHz angepasst (`dsi_hal` Warnung beim Start); Hintergrundbeleuchtung.
- Ursache: Der Treiber hob den DPI-Takt von 70 auf 80 MHz an; bei 160 MB/s aus dem PSRAM gingen der Anzeige
  beim Zeichnen und Drehen ganzer Bilder kurz die Pixel aus (schwarzer Blitz). Fix: `DPI_CLOCK_MHZ = 60`
  (genau einstellbar, ~51 Hz); dazu das teilweise Neuzeichnen (5b).

## 4. Menü "Maschinen": Versionslabel der gespeicherten Pools anzeigen – später

- Heute zeigt das Menü pro Steuergerät nur "SA", "NAME" und "gespeicherte Versionen: N" sowie
  "Speicher: N Pools".
- Gewünscht: jedes gespeicherte Versionslabel im Klartext (z. B. `LOGEAC2`), am besten mit Größe und
  Datum, und welches davon gerade aktiv ist. Dann wäre Problem 2 sofort sichtbar gewesen
  (Label `LOGEAC2`, aber 22986 Bytes). Optional einzelne Versionen löschen.
- Außerdem den Hersteller des Steuergeräts zeigen: Manufacturer Code aus dem NAME (Bits 21–31), wenn
  möglich mit Herstellernamen aus der ISOBUS-Herstellerliste (isobus.net), sonst nur die Nummer.
  Beispiel: NAME A00A80008B9FFED0 → Manufacturer Code 1116. Gleiches gilt für Funktion/Geräteklasse.
- Quelle: `object_pool_store` (Dateiname `<NAME low 32 bit>_<Label hex>.iop`) → Label aus dem Dateinamen
  zurückwandeln, Größe per `stat`.

## 5. Buttons ohne Fläche und Rahmen → Change Background Colour unsichtbar – behoben, am Board getestet

- Symptom (DIDO-Pool): Ein-/Ausgänge sind Buttons 80x80 (Hintergrund 8 grau, Rahmen 15 navy, Q latchable)
  mit transparenter Output Number darin. Auf espVT fehlen Fläche und Rahmen; Change Background Colour
  vom Steuergerät (Zustandsanzeige) ist nicht zu sehen. Touch geht, Ausgang schaltet.
- Ursache: `main/vt_scene_renderer.cpp` (`case Type::Button`, ~Zeile 1191) zeichnet absichtlich nichts außer den
  Kindern; Kommentar (jaworeA, 1f240216): "AgIsoVirtualTerminal leaves the button face and its proprietary
  border transparent".
- Soll nach ISO 11783-6 (Button-Objekt, Options-Bits): Fläche in Hintergrundfarbe, außer Bit 3
  TransparentBackground; Rahmen in Rahmenfarbe, außer Bit 2 SuppressBorder bzw. Bit 5 NoBorder (dann Fläche
  über die ganze Größe); Kinder im Inneren der Fläche; latched/gedrückt sichtbar (Bit 1); Disabled (Bit 4)
  proprietär, z. B. ausgegraut.
- Bei der Umsetzung: mateo (jaworeA) als Autor seines Codes respektieren, Änderung mit Co-Authored-By.

## 5a. Keine Rückmeldung beim Drücken von Buttons und Softkeys – behoben (Branch `feature/button-pressed-indication`)

- Der Rahmenbereich (4 px) eines Buttons ist eine 3D-Kante aus der Rahmenfarbe: Licht = Farbe verdoppelt,
  Schatten = halbiert (wie die ISO-Designer-Vorschau, Navy → Blau / dunkles Navy). Gedrückt oder eingerastet
  umgekehrt, Inhalt 2 px nach rechts unten. Softkeys: 1 px schwarze Linie, 3 px Kante auf der Fläche.
- Unterschied zum ISO-Designer: dort sitzt der Inhalt gedrückt eher höher; hier klassisch nach rechts unten.

## 5b. LVGL als Unterbau? – entschieden: nein

- Der VT-Renderer bleibt (auf ISO-Objekte zugeschnitten, LVGL-Widgets bringen eigenes Layout/Stil mit).
- Umgesetzt: nur geänderte Bereiche neu zeichnen (Branch `feature/partial-redraw`). Nach Change Numeric/String
  Value, Background Colour, Font/Line/Fill Attributes, Enable/Disable, List Item und gedrückten Buttons zeichnet
  der Renderer nur die Rechtecke der betroffenen Objekte neu, die PPA dreht nur diese Blöcke. Alles andere
  (Maskenwechsel, Makros, Objektzeiger, unbekannte Kommandos) zeichnet weiter das ganze Bild. Nur auf dem
  JC8012P4; das RGB-Backend (Waveshare) zeichnet weiter ganze Bilder.
- LVGL eventuell nur für lokales Menü und Statusbildschirm.

## 6. Darstellung mit AgIsoVirtualTerminal (halb)automatisch abgleichen – später

espVT enthält keinen AgIsoVT-Code (AgIsoVT zeichnet mit JUCE, espVT mit `vt_scene_renderer.cpp`); einziges
Submodule bleibt AgIsoStack++. Abgleichen lässt sich das Ergebnis:

1. **Referenzbilder (zuerst):** `vt_scene_renderer.cpp` auf dem Host übersetzen, `lcd_panel` zeichnet in einen
   RGB565-Puffer → PNG. Pool-Korpus: logiBUS-Workspaces (DIDO, PWM, Joystick, Scroll, …) und AgIsoStack-Testpools.
   Dieselben Pools in AgIsoVT rendern (Linux, `xvfb`, Screenshot-Modus) und ISO-Designer-Vorschau dazu.
   Skript vergleicht und erzeugt eine Übersicht (Pool, Maske, 3 Bilder, Abweichung in %).
   Hätte Punkt 5 (Buttons ohne Fläche/Rahmen) sofort gezeigt; hilft auch beim Debuggen ohne Board.
2. **Gemeinsame Regeln upstream:** Reine Regeln (Button-Fläche/Rahmen, Transparenz laut Optionen, sichtbare
   Maske #340) als kleine Helfer mit Unit-Tests in AgIsoStack++, beide VTs nutzen sie.
3. **Änderungen beobachten:** Wöchentliche Prüfung der AgIsoVT-Commits an Render-Komponenten
   (z. B. `ButtonComponent`, `OutputNumberComponent`), Liste der passenden Stellen in `vt_scene_renderer.cpp`,
   Entscheidung von Hand.

## 6a. Touch nach ISO 11783-6 4.6.18 (Auskunft Professor-ISOBUS, 2026-11-28)

- Multi-Touch ist nicht nötig: ohne gleichzeitige Betätigung (D.9 Get Hardware Response Byte 4, Bit 4 Softkeys,
  Bit 5 Buttons = 0) ist nur eine Taste aktiv, eine zweite Berührung während der ersten wird ignoriert.
  espVT meldet Byte 4 = `0x0F`, Bits 4/5 = 0 → passt. Pointing Event (H.6) hat genau einen Punkt.
- Behoben (Branch `fix/touch-first-finger`): Loslassen erst, wenn alle Finger weg waren. Jetzt wird der erste
  Finger an der Controller-ID verfolgt und sofort released, wenn er abhebt.
- Offen: **Button wird während des Haltens ausgeblendet** (Hide, Maskenwechsel, Pool-Update): 4.6.18 verlangt
  dann released an das Objekt und dass die Taste bis zum Loslassen ignoriert wird. Prüfen, ob espVT das tut.
- Offen: **Get Hardware Byte 4 = `0x0F`** meldet auch Bit 2 (mehrere Audio-Frequenzen) und Bit 3 (einstellbare
  Lautstärke). Auf dem JC8012P4 ist der Ton noch nicht portiert → dort falsche Angabe. Wert im vendored Stack
  fest verdrahtet (`isobus_virtual_terminal_server.cpp`, GetHardwareMessage); sollte pro Board aus den
  tatsächlichen Fähigkeiten kommen (beim Submodule-Wechsel upstream als virtuelle Funktion vorschlagen?).

## 7. Hardware-Notiz Adapterboard

- Kein Signal an RX (`PIN:1 EDGE:0`): VIO am Transceiver fehlte, Ursache war eine schlechte Lötstelle
  am ZIF-Pin 13/14 (VDDA 3,3 V). Nach Nachlöten läuft CAN.
- Rückspeisung prüfen (AEF-Teststand, 2026-11-30): Nach dem Umstecken (USB ab, CAN-/PEAK-Adapter blieb dran)
  lief der GSL3680-Touch bei jedem Boot nicht mehr (`startup_chip … 0xb0 = 0,0,0,0` statt `5a,5a,5a,5a`),
  über alle Images. Erst komplett stromlos (USB und CAN ab, ~10 s) lief er wieder. Prüfen, ob das Adapterboard
  das Board über VIO oder 5 V halb versorgt, wenn USB fehlt, und ob es eine Diode bzw. Trennung braucht.

## 8. GSL3680: fehlgeschlagener Firmware-Start wird nicht erkannt – später

- `esp_lcd_touch_gsl3680_init()` liest nach dem Firmware-Laden 0xb0, wertet das Ergebnis aber nicht aus
  (`read_ram_fw` bzw. die Prüfung auf `5a5a5a5a` wird nicht verwendet). Bei `0,0,0,0` meldet espVT trotzdem
  "GSL3680 touch ready", es kommen nur keine Touch-Ereignisse und kein Fehler im Log.
- Die Meldung "gsl3680 startup_chip failed read 0xb0 = …" erscheint auch im Erfolgsfall (Text irreführend).
- Vorschlag: nach dem Laden 0xb0 prüfen; bei Fehler Reset und Firmware einmal neu laden; wenn es dann noch
  fehlschlägt, `ESP_LOGE` und auf dem Statusbildschirm "Touch nicht bereit" anzeigen.

## 9. Absturz bei großem Objektpool (JC8012P4) – behoben (Fork-PR #16)

- Andex 1304 PRO (176 KB, 2149 Objekte) brachte den P4 bei jedem Upload zum Absturz: libstdc++ der
  P4-Toolchain legt pro `shared_ptr` einen FreeRTOS-Mutex im internen RAM an, bis das RAM leer ist.
- Fix: atomare Lock-Policy und `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=0` für den P4. Siehe espressif/crosstool-NG#82.

## 10. Hintergrundbeleuchtung bei Bedarf ganz aus (oder dimmen) – nur notiert (2026-12-03)

- Wunsch: Die Hintergrundbeleuchtung bei Bedarf komplett auf 0 schalten können. Vorerst nicht umsetzen.
- Stand: Die Beleuchtung wird beim Start eingeschaltet und danach nie wieder aus; Dimmen gibt es nicht.
  - JC8012P4: GPIO23, in `main/lcd_backend_dsi.cpp` auf High gesetzt. Low schaltet aus, Dimmen ginge per
    LEDC-PWM am selben Pin.
  - Waveshare 7B: Ausgang EXIO2 am CH32V003-IO-Expander (`main/board_support_waveshare7b.cpp`). Ein/Aus geht,
    ob der Expander PWM kann, ist nicht geprüft.
  - Waveshare 5: Ausgang EXIO2 am CH422G-IO-Expander (`main/board_support_waveshare5.cpp`). Nur Ein/Aus; der
    CH422G hat keine PWM.
- Vor der Umsetzung klären:
  - Auslöser: Knopf im MENU, Abschaltung nach einer Zeit ohne Berührung oder Signal über den Bus?
  - Aufwecken per Touch, ohne dass diese Berührung als Eingabe ans Working Set geht.
  - Eine Alarmmaske muss das Display wieder einschalten. Das gibt es noch nicht: Heute rendert die
    Maskenbehandlung nur die Maske und startet den Alarmton, die Beleuchtung fasst sie nicht an.

## 11. P4: Stacks der AgIsoStack-Threads ins PSRAM – nur notiert (2026-12-03)

- Anlass: AEF ISO11783-06-013. Verschachtelte VT-Makros laufen rekursiv auf dem Stack des CAN-Threads
  (`isobus`, 24 KB). Behoben ist das mit `-Os` für `isobus_virtual_terminal_server.cpp` (Frame von
  `process_connection_dependent_messages()` 7168 → 480 Bytes, ca. 1 KB pro Makro-Ebene) und einer Grenze von
  8 Ebenen bzw. 6 KB Rest-Stack (Branch `fix/aef-vt-connection`). Mit einem großen PSRAM-Stack würde der
  Stack die Tiefe auf dem P4 nicht mehr begrenzen; die Grenze von 8 Ebenen bleibt aber, solange sie nicht
  bewusst geändert wird.
- Warum das auf dem P4 geht: `sdkconfig.defaults.esp32p4` setzt `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`
  (damit `SPIRAM_FLASH_LOAD_TO_PSRAM`). Der Code läuft aus dem PSRAM; Flash und PSRAM hängen an getrennten
  MSPI-Bussen. ESP-IDF 6.1.1 lässt den Cache bei Flash-Operationen dann an und serialisiert nur den
  Flash-Zugriff (`components/spi_flash/spi_flash_os_func_app.c`, Zweig `!MMAP_EXECUTABLES_FROM_FLASH`).
  Abgeschaltet wird er nur noch, wenn beim Schreiben/Löschen noch Flash-Bereiche per mmap eingeblendet sind
  (`flash_mmap_remain()`). Ein PSRAM-Stack übersteht also SPIFFS- und NVS-Schreibzugriffe.
- Beim S3 läuft der Code aus dem Flash; dort wird der Cache bei Flash-Operationen abgeschaltet, PSRAM-Stacks
  bleiben tabu (daher auch: SPIFFS vor dem RGB-Scanout mounten).
- Umsetzung, falls nötig:
  - `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y` in `sdkconfig.defaults.esp32p4`
  - in `main/app_main.cpp` nur für den P4: `pthread_config.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT`
    und z. B. 64 KB `stack_size`
  - am Board prüfen: Store Version (SPIFFS) und Speichern der Einstellungen (NVS) bei laufendem Working Set;
    ob ein mmap-Bereich eingeblendet bleibt (dann würde der Cache doch abgeschaltet); Laufzeit der
    Pool-Verarbeitung mit Stack im PSRAM.
