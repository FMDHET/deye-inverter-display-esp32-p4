# Die Menüs am Gerät

Das Zahnrad oben rechts öffnet die Einstellungen. Links stehen acht Reiter, oben eine Leiste mit „Zurück", dem Titel und rechts einem Knopf, der sich je nach Reiter ändert: „Scan" im WLAN-Reiter, „+ Gerät" bei den Netzwerkgeräten, „Speichern" bei den übrigen.

![Legende des Hauptbildschirms](https://raw.githubusercontent.com/FMDHET/deye-inverter-display-esp32-p4/main/docs/img/dashboard-legend.png)

## WLAN

Verbindungsstatus, Netzsuche und die Liste der gespeicherten Netze. Ausführlich erklärt unter [WLAN und Ersteinrichtung](WLAN-und-Captive-Portal#einrichtung-direkt-am-gerät).

Speichern und Löschen melden ihr Ergebnis. Lässt sich ein Netz nicht speichern (Liste voll oder Speicherfehler), versucht das Gerät die Verbindung trotzdem und schreibt für 20 Sekunden „Netz NICHT gespeichert" in die Statuszeile. Lässt sich ein Netz nicht löschen, bleibt es in der Liste stehen und die Statuszeile sagt es — die Liste zeigt immer, was wirklich gespeichert ist. Die Weboberfläche und das Anmeldeportal melden dasselbe.

Ein gelöschtes Netz bleibt gelöscht. Geräte aus der Zeit mit nur einem WLAN hatten ihren alten Einzeleintrag behalten; war die Liste leer, wurde er beim nächsten Start wieder übernommen — das zuletzt gelöschte Netz tauchte samt Passwort wieder auf. Jetzt wird der Alteintrag nach der Übernahme entfernt, und das Löschen des letzten Netzes nimmt ihn mit.

## Display

| Einstellung | Was sie macht |
| --- | --- |
| **Helligkeit** | 0 bis 100 %. Die Hintergrundbeleuchtung wird nicht wirklich gedimmt, sondern sehr schnell ein- und ausgeschaltet (Pulsweitenmodulation). Fürs Auge sieht das aus wie dimmen. |
| **Kontrast** | 0 bis 100 %. Legt einen halbtransparenten grauen Schleier über das Bild — ein Softwaretrick, weil das Panel selbst keinen Kontrastregler hat. 100 % heißt: kein Schleier. |
| **Standby** | Beleuchtung nach einer Weile ohne Berührung ausschalten: Aus / 30 s / 1 / 2 / 5 / 10 min. Eine Berührung weckt wieder auf — und *nur* das: der Aufweck-Tipp wird nicht an den Knopf oder Schieber darunter weitergegeben, sonst würde Aufwecken am linken Rand den Netz-Sollwert verschieben. Ein Tipp im Web-Spiegel wirkt dagegen sofort auf das Bedienelement, weil man dort sieht, wohin man zielt. Das Programm läuft dabei normal weiter, nur das Licht ist aus. |
| **Ausrichtung** | Normal oder um 180° gedreht — für Geräte, die kopfüber montiert sind. |

## Mod TCP — Geräte im Netzwerk

Hier steht die Liste der Geräte, die über das Netzwerk abgefragt werden. „+ Gerät" oben rechts legt einen neuen Eintrag an, Antippen bearbeitet einen bestehenden.

| Feld | Erklärung |
| --- | --- |
| **Name (Anzeige)** | Freier Text, nur zur Wiedererkennung — z. B. „PV Garage" oder „Süd". Erscheint in den Detailfenstern. |
| **aktiv** | Aus bedeutet: wird nicht abgefragt. Praktisch zum Eingrenzen von Problemen, ohne den Eintrag zu löschen. |
| **Hersteller** | Fronius, Deye oder Eltako. Bestimmt, wie das Gerät gelesen wird — **hier passieren die meisten Fehler**, siehe [Modbus-TCP](Modbus-TCP#die-falle-mit-dem-eltako-zähler). |
| **Geräte-Typ** | Die Rolle: Netzzähler, Wechselrichter, Batterie und so weiter. Bestimmt, welchen Kreis auf dem Bildschirm der Wert füttert. |
| **IP-Adresse** | die Adresse im Netzwerk |
| **Port** | fast immer 502, die Standard-Tür für Modbus |
| **Slave-ID** | Die Gerätenummer. Mehrere Geräte dürfen dieselbe IP mit verschiedenen IDs haben — bei Wechselrichtern hinter einem gemeinsamen Datenlogger ist das der Normalfall. |
| **Poll (ms)** | Wie oft gefragt wird. 200 bis 60000, Standard 2000 (also alle zwei Sekunden). |
| **Timeout (ms)** | Wie lange auf Antwort gewartet wird, bevor der Versuch als gescheitert gilt. 100 bis 10000, Standard 500. Bei langsamen Datenloggern hochsetzen. |
| **Vorzeichen umkehren** | Für einen Zähler, der andersherum angeschlossen ist (Ein- und Ausgang vertauscht). Dreht die gemessene Leistung um, gesamt und je Phase, bevor irgendetwas sie verwendet: Anzeige, Hausbilanz, MQTT und der Zähler, den der Deye zu hören bekommt. Gilt für Eltako- und Fronius-Zähler. Die Energiezählerstände im Zähler selbst bleiben vertauscht, die liest das Gerät nicht. In der Liste steht danach „[umgekehrt]" hinter dem Gerät, in `/api/meter` `"inv":1`. |
| **Regelt Deye** | Nur für Geräte mit der Rolle „Zähler am Netzübergabepunkt". Sind zwei Netz-Zähler angelegt (etwa der Eltako und der Fronius Smart Meter), bestimmt dieser Schalter, auf welchen der Deye regelt. Einschalten nimmt ihn allen anderen Geräten weg. Ist er nirgends an, regelt der erste Netz-Zähler der Liste. In der Liste steht „[regelt]" hinter dem Gerät. Dasselbe geht im Web unter „Zähler & Deye" → „Der Deye regelt auf". Mehr dazu in [Modbus-TCP](Modbus-TCP#zwei-netz-zähler-welcher-regelt). |

Oben steht eine laufende Zeile mit Verbindungszählern und aktuellen Werten — praktisch, um sofort zu sehen, ob ein neu angelegtes Gerät antwortet.

**Hersteller und Geräte-Typ müssen zusammenpassen.** Nicht jeder Treiber liefert jeden Typ, deshalb lehnen Display und Web unpassende Paare beim Speichern ab:

| Hersteller | erlaubte Geräte-Typen |
| --- | --- |
| Fronius | Zähler am Netzübergabepunkt, Zähler vor dem Wechselrichter, Wechselrichter, Batterie |
| Deye | Wechselrichter, Batterie — **kein Zähler**: der Deye-Treiber liefert keinen Netzwert, ein „Deye als Netzzähler" bliebe für die Regelung stumm |
| Eltako | die drei Zähler-Typen (Netzübergabepunkt, vor dem Wechselrichter, vor dem Deye-WR) |

**Gleichzeitig am Display und im Web bearbeiten.** Die Liste am Display ist eine Kopie der gespeicherten. Sie wird beim Öffnen der Einstellungen, beim Wechsel auf diesen Reiter und vor dem Öffnen eines Geräts neu geladen. Hat inzwischen jemand im Web etwas gespeichert (ein Gerät geändert, einen anderen Regelzähler gewählt), wird am Display **nichts** gespeichert: der Dialog schließt sich, die Liste zeigt den aktuellen Stand, und darunter steht der Hinweis. Früher schrieb das Display in diesem Fall seine alte Kopie zurück und drehte damit zum Beispiel die Zählerwahl aus dem Web um. Unter der Liste steht jetzt auch, ob das letzte Speichern oder Löschen gelungen ist.

**Zwei Browser, eine Liste.** Auch die Weboberfläche nennt ein Gerät über seinen Platz in der Liste. Zeigen zwei Browser „Netz, Ost, West" und der erste löscht „Netz", stünde im zweiten an Platz 1 weiter „Ost", auf dem Gerät dort aber inzwischen „West". Deshalb liefert `GET /api/cfg` zu jedem Gerät einen Fingerabdruck (`key`) und einen für die ganze Liste (`dev_rev`). Beim Ändern oder Löschen schickt die Seite beide mit (`key`, `rev`). Passt einer nicht mehr zum gespeicherten Stand, ändert das Display **nichts** und antwortet „Die Geräteliste wurde inzwischen geändert … bitte neu laden" (`stale: true`); die Seite schließt den Dialog und lädt die Liste neu. Damit bleibt auch die Zuordnung der PV-Felder beim richtigen Gerät. Wer `POST /api/cfg/dev` aus eigenen Skripten mit `idx` ≥ 0 aufruft, muss `key` und `rev` aus der letzten Abfrage mitgeben; ein neues Gerät (`idx` −1) braucht beides nicht.

**Der Regelzähler wechselt nicht nebenbei.** Würde ein Speichern oder Löschen den Zähler ändern, auf den der Deye regelt (ein anderer übernimmt, keiner bleibt übrig, oder IP, Slave-ID, Hersteller oder Vorzeichen des aktiven Zählers ändern sich), nennt der Dialog das in der Titelzeile und speichert erst beim zweiten Antippen.

**Geräteliste und PV-Felder des Energiemanagers.** Ein PV-Feld merkt sich sein Messgerät selbst: IP-Adresse, Port und Slave-ID (ab Build 457). Der Platz in der Liste spielt keine Rolle mehr; auch nach dem Wiederherstellen einer Sicherung sucht das Feld sein Gerät neu. Korrekturfaktor und Tageskurve laufen weiter. Bekommt ein Gerät in seinem Dialog eine andere Adresse, geht das Feld mit. Wird es gelöscht, hat das Feld keine Messung und zeigt „fehlt in der Geräteliste"; steht das Gerät wieder in der Liste, misst das Feld dort weiter. Wählt man für ein Feld ein **anderes** Gerät, beginnt der Faktor bei 1,0 ([Energiemanager](Energiemanager#pv-prognose-und-kalibrierung)). Lässt sich die Geräteliste nicht speichern, bleibt auch bei den Feldern alles beim Alten.

## Mod RTU — die Zweidrahtleitungen

Für jeden der beiden Busse (A hängt an GPIO 52/51, B an GPIO 50/49):

| Feld | Werte |
| --- | --- |
| **Schalter** | Bus ein oder aus |
| **Rolle** | *Master* = wir fragen den Deye. *Slave* = wir geben uns als Stromzähler aus. |
| **Slave-ID** | Als Master: welche Nummer wir ansprechen. Als Slave: auf welche Nummer wir antworten. |
| **Baud** | 4800 / 9600 / 19200 / 38400. Muss mit der Einstellung im Wechselrichter übereinstimmen, üblich ist 9600. |

Darunter der **Selbsttest** — der prüft die eigene Hardware, ohne dass der Wechselrichter beteiligt ist. Sehr nützlich zum Eingrenzen von Verkabelungsfehlern, siehe [Modbus-RTU](Modbus-RTU#der-selbsttest).

| Feld | Werte |
| --- | --- |
| **Bei Zählerausfall 0 W liefern für** | unbegrenzt / 30 s / 60 s / 120 s (Voreinstellung 60 s). Wie lange der emulierte Zähler nach dem Ausfall des echten Netzzählers noch mit „0 Watt" antwortet, bevor er ganz verstummt. Danach erkennt der Deye den Zählerausfall und regelt mit seinem eigenen Stromwandler weiter. Warum das die sichere Reihenfolge ist: [Modbus-RTU](Modbus-RTU#und-jetzt-der-wichtige-teil). |

Ganz unten der Abschnitt **TCP-Bridge**. Damit wird das Display zum Modbus-Gateway: Programme im Netzwerk erreichen über Port 502 die Register des Deye, ohne eigenen RS485-Adapter.

| Feld | Werte |
| --- | --- |
| **Schalter** | Brücke ein oder aus. Standard: aus. |
| **Port** | 502 / 503 / 1502 / 5020. Standard 502. |
| **Erreichbare Busse** | Welche der beiden Leitungen über das Netz erreichbar sind — beide gleichzeitig ist erlaubt. Nur Busse in der Rolle *Master* werden gebrückt. |

Alles Weitere — Unit-ID-Zuordnung, Fehlercodes, Home-Assistant-Beispiel — steht unter [Modbus-Brücke](Modbus-Bridge).

## MQTT

Broker-Adresse, Port, Zugangsdaten, Basistopic und drei Schalter (Retain, HA Discovery, Last Will). Was die Schalter bedeuten, steht unter [MQTT und Home Assistant](MQTT-und-Home-Assistant#die-drei-schalter-erklärt).

## Zeit

Zeitabgleich über das Internet ein- oder ausschalten, Server und Zeitzone. Siehe [Zeit und VPN](Zeit-und-VPN#die-uhr).

## VPN

WireGuard-Tunnel für den Fernzugriff: Schlüssel, Adressen, Gegenstelle. Siehe [Zeit und VPN](Zeit-und-VPN#wireguard-tunnel).

## System

**Netzanschluss (SLS-Schalter)** — hier stellst du ein, wie viele Ampere dein Hauptschalter hat: Deaktiviert / 16 / 20 / 25 / 35 / 50 / 63 A. Darunter zeigt das Gerät die daraus berechnete Grenze, zum Beispiel:

```text
Max. Export: 21,7 kW  (35 A × 3 × 230 V × 90%)
```

Diese Grenze bremst die Zwangsentladung, damit dein Hausanschluss nicht überlastet wird. Erklärung: [Der SLS-Schutz](Deye-Steuerung#der-sls-schutz).

**Web-Zugriff** — ein Passwort für alles, was über das Netz etwas **ändert**:

| geschützt | offen |
| --- | --- |
| Firmware- und Dateisystem-Update, Neustart, Rückfall (`/ota…`) | alle Anzeigeseiten und Messwerte (`/deye`, `/api/live`, `/api/meter`, `/api/deye/live`) |
| Register schreiben (`/deye/write`) | Register lesen (`/deye/read`) |
| Sollwert und Phasenmanipulation (`/api/meter/manip`), Regelzähler (`/api/meter/src`) | `GET /ota` (Version, Speicher, Neustartgrund) |
| Fronius-Simulator und Modbus-Bridge einstellen (`/api/frm/set`, `/api/gw/set`), Mitschnitt umschalten (`/api/mbtrace?level=…`) | deren Status (`/api/frm`, `/api/gw`, `/api/mbtrace`) |
| Fernbedienung über den Web-Spiegel (`/touch`, `/key`, `/paste`) | das Spiegelbild selbst |
| Log (`/log`) und Sicherung (`/config`) | |
| Wirkungsgrad-Statistik zurücksetzen (`/api/deye/eff/reset`) | |

Was etwas ändert, wird mit `POST` aufgerufen; die alten `GET`-Aufrufe funktionieren in dieser Version noch und sind abgekündigt ([Web-Mirror](Web-Mirror#ändern-nur-noch-mit-post)). Das Web-Passwort darf höchstens 31 Byte lang sein.

Leeres Feld = kein Schutz, genau wie vor dieser Funktion. Gesetzt wird das Passwort **nur hier am Gerät** — vor dem Display zu stehen ist der einzige Nachweis, den das Netzwerk nicht fälschen kann. Der Haken auf der Tastatur speichert.

Im Browser fragt danach ein normales Anmeldefenster (der Benutzername ist beliebig, es zählt nur das Passwort), auf der Kommandozeile:

```bash
curl -u :meinPasswort -X POST --data-binary @build/deye_display.bin http://<ip>/ota
```

> [!WARNING]
> Das ist HTTP-Basic ohne Verschlüsselung: es hält einen Irrtum oder einen neugierigen Mitbewohner ab, nicht jemanden, der den Netzverkehr mitliest. Von außen erreichbar sollte das Gerät nur über den [VPN-Tunnel](Zeit-und-VPN) sein. Zwei Wege bleiben ohnehin ungeschützt, weil ihr Protokoll kein Passwort kennt: die **Modbus-Brücke auf Port 502** und **MQTT-Kommandos** — wer den Broker erreicht, kann den Akku umschalten.

**Notfall-WLAN (Passwort)** — das Netz, das aufgeht, wenn kein bekanntes WLAN erreichbar ist. Bis hierhin gab es dafür nur die Konstante im Quelltext (`deyedisplay`), die damit auf jedem Gerät gleich und öffentlich bekannt war; die Funktion zum Ändern existierte, hatte aber keinen Aufrufer. Jetzt steht das Feld hier, und die Zeile darunter sagt, woran man ist:

| Anzeige | Bedeutung |
| --- | --- |
| „Standardwert aus dem Quelltext — steht öffentlich" | noch nie geändert |
| „unter 8 Zeichen — das Notfall-WLAN wäre OFFEN" | WPA2 kennt keinen kürzeren Schlüssel, das Gerät macht daraus ein offenes Netz |
| „eigenes Passwort gesetzt" | in Ordnung |

Wirksam wird es, wenn das Notfall-WLAN das nächste Mal aufgeht — ein laufender Zugangspunkt wird nicht mitten im Betrieb umgestellt. Erlaubt sind 8 bis 63 **Byte** (ein Umlaut zählt doppelt); dieselbe Grenze gilt jetzt überall, auch in der Sicherung.

**Einstellungen sichern** — `GET /config` liefert alles, was du je eingestellt hast, als eine JSON-Datei: WLAN-Netze samt Passwörtern, MQTT-Zugang, Geräteliste, Zähler-Einstellungen und den **privaten WireGuard-Schlüssel**. Genau der ist der Grund für diese Funktion: er steht nirgendwo sonst, und ein gelöschtes NVS bedeutet, den Tunnel auf beiden Seiten neu einzurichten.

```bash
curl -u :meinPasswort http://<ip>/config -o deye-display-config.json     # sichern
curl -u :meinPasswort -X POST --data-binary @deye-display-config.json      http://<ip>/config                                                  # zurueckspielen
curl -u :meinPasswort -X POST http://<ip>/ota/reboot                     # wirksam werden
```

Was die Sicherung zusichert (nach Build 432):

* **Sie enthält, was im Gerät steht.** Passwörter mit Anführungszeichen, Rückstrich oder Umlauten werden korrekt als JSON kodiert, und das Passwort des Notfall-WLANs passt in voller Länge hinein (früher gingen 32 bis 63 Zeichen verloren und es stand stattdessen das Werkspasswort in der Datei). Lässt sich eine gespeicherte Einstellung nicht lesen, gibt es **keine** Datei, sondern HTTP 500 mit dem Grund — nie einen Ersatzwert.
* **Zurückspielen ist alles oder nichts, was die Prüfung angeht.** Erst wird die ganze Datei geprüft: `device` muss `deye-display` sein, `format` muss `1` sein, jeder Wert in `scalars` muss Typ und Bereich einhalten, jeder Block in `blobs` muss sich dekodieren lassen und die richtige Länge haben. Stimmt irgendetwas nicht, antwortet das Gerät mit HTTP 400 und `{"ok":false,"error":"<Bereich>: <Grund>"}` und hat **nichts** geändert. Früher waren die ersten Werte dann schon geschrieben.
* **Die Antwort sagt je Bereich, was geschah.** `areas` nennt für jeden Bereich `applied` (übernommen), `absent` (stand nicht in der Datei, bleibt wie es war) oder `failed` (stand gültig in der Datei, ließ sich aber nicht speichern). Dazu die Summen `applied`, `absent`, `failed`; `skipped` (= `absent` + `failed`) gibt es weiter für ältere Skripte. Bei `failed` > 0 ist `ok` `false` und der Status HTTP 500.
* **Ein bekannter Zielkonflikt wird vorher gemeldet.** Läuft am Deye ein Zwangsbetrieb oder steht seine Rücknahme noch aus, ist das Steuerziel (Bus und Adresse) gesperrt. Eine Sicherung, deren `mb_rtu`-Block dieses Ziel ändern würde, wird als Ganzes abgelehnt (HTTP 400, `"error":"mb_rtu: wuerde Steuerbus oder Adresse des Deye aendern …"`), **bevor** irgendetwas geschrieben ist. Früher fiel das erst beim Schreiben dieses Blocks auf — Geräteliste und WLAN-Liste der Sicherung waren dann schon übernommen, die RTU-Einstellung nicht. Beginnt der Zwangsbetrieb erst *während* des Imports, bleibt es beim Bericht je Bereich (`mb_rtu`: `failed`).
* **Die Kartenreihenfolge aller Reiter ist dabei.** Neben `sec_order` (Reiter „Live-Werte") stehen `sec_order_em`, `sec_order_inv`, `sec_order_cfg`, `sec_order_regs`, `sec_order_frm`, `sec_order_sys` und `sec_order_emtiles` (die Energie-Kacheln) in `scalars`. Leer heißt „eingebaute Reihenfolge". Fehlen sie in einer älteren Sicherung, bleibt die Reihenfolge des Geräts unberührt.
* **Keine Sicherung aus Werkswerten.** Ist der Einstellungsspeicher beim Start nicht lesbar (siehe [Fehlersuche](Fehlersuche#der-einstellungsspeicher-ist-nicht-lesbar)), gibt es weder Export noch Import — eine Datei aus lauter Ersatzwerten sähe aus wie eine Sicherung und wirkte beim Zurückspielen wie ein Werksreset.
* **Zugangsdaten stehen nie im Protokoll.** Fehlermeldungen und Log nennen nur den Bereich.

```json
{"ok":true,"applied":15,"absent":2,"failed":0,"skipped":2,
 "areas":{"brightness":"applied","ap_psk":"applied","web_pw":"applied","mb_devices":"applied","wg":"absent","em":"applied"},
 "note":"Neustart noetig (POST /ota/reboot)"}
```

(Im Beispiel gekürzt; `areas` führt immer alle 23 Bereiche auf.)

Die Datei enthält Passwörter im Klartext — entsprechend aufbewahren. Zurückgespielt wird nur, was auch hineingehört: eine Datei ohne `"device": "deye-display"` wird abgelehnt, und ein Datenblock mit unerwarteter Länge (etwa aus einer neueren Firmware) wird übersprungen statt halb angewendet. Die Antwort sagt, wie viele Felder übernommen und wie viele übersprungen wurden.

> [!CAUTION]
> Eine Sicherung eines **anderen** Displays einzuspielen überschreibt auch die WLAN-Liste — danach hängt das Gerät möglicherweise in einem Netz, in dem du es nicht erreichst. Das Notfall-WLAN und der Bildschirm bleiben der Rückweg.

---

## Die Bildschirmtastatur

Textfelder öffnen eine Tastatur mit deutschem Layout, Umlauten und Umschaltung zwischen Groß- und Kleinschreibung (`ABC` / `abc`).

Dass die Umlaute funktionieren, ist übrigens nicht selbstverständlich. Die in LVGL eingebauten Schriftarten sind vorgefertigte Bilder von Buchstaben und enthalten nur den englischen Zeichensatz — kein ä, ö, ü, ß. Deshalb liegt in der Firmware eine echte Schriftdatei (Montserrat), aus der die Buchstaben zur Laufzeit berechnet werden. Für die Symbole (Zahnrad, WLAN-Bögen, Batterie) wird weiter die eingebaute Bildschriftart benutzt, weil die Schriftdatei diese Symbole nicht hat.

Bequemer als jede Bildschirmtastatur: über den [Web-Mirror](Web-Mirror) mit der richtigen Tastatur tippen und aus der Zwischenablage einfügen. Bei WireGuard-Schlüsseln ist das praktisch Pflicht.

## Speichern

Reiter mit einfachen Feldern (Display, Mod RTU, MQTT, Zeit, VPN) speichern über den Knopf „Speichern" oben rechts. Die Geräteliste und die WLAN-Liste speichern jeden Eintrag einzeln beim Bestätigen.

Alles landet im NVS-Speicher und übersteht Neustarts und Firmware-Updates.

> [!IMPORTANT]
> Eine Eigenheit für alle, die am Programm arbeiten: der Einstellungsbildschirm wird beim Start absichtlich **zuletzt** aufgebaut — nach allen anderen Programmteilen. Grund: die Reiter lesen ihre Werte aus den Programmteilen, nicht direkt aus dem Speicher. Baut man sie zu früh auf, sind diese noch leer, die Felder bleiben leer, und ein Druck auf „Speichern" würde die echten Einstellungen mit Leere überschreiben. Wer die Startreihenfolge in `main.c` ändert, muss das im Blick behalten — siehe [Architektur](Architektur#die-startreihenfolge).
