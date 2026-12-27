# Modbus-TCP — Geräte über das Netzwerk auslesen

Hier geht es um die Geräte, die über das normale Netzwerk abgefragt werden: die Fronius-Wechselrichter und der Eltako-Stromzähler. Wenn dir „Modbus" oder „Register" nichts sagen, lies zuerst das [Glossar](Glossar#wie-geräte-miteinander-reden).

> [!NOTE]
> Auf dieser Seite **fragt das Display** andere Geräte. Für die Gegenrichtung — ein Programm im Netz fragt über das Display den Deye ab — siehe [Modbus-Brücke](Modbus-Bridge).

## Die Grundidee

Jedes Gerät im Netzwerk hat eine IP-Adresse. Fragt man es auf Port 502 nach einem Register, antwortet es mit einer Zahl. Genau das macht diese Firmware — für bis zu **8 Geräte gleichzeitig**.

Ein Gerät wird durch zwei Angaben beschrieben:

* **Hersteller** — sagt, *wie* man mit dem Gerät redet, also in welchen Registern welche Werte stehen.
* **Rolle** — sagt, *wofür* der Wert gut ist, also welchen Kreis auf dem Bildschirm er füttert.

Dazu kommen die üblichen Verbindungsangaben: IP, Port, Slave-ID, wie oft gefragt wird und wie lange man auf Antwort wartet.

## Hersteller: welche Sprache spricht das Gerät?

| Hersteller | Wie gelesen wird | Besonderheit |
| --- | --- | --- |
| **Fronius** | FC03, nach dem SunSpec-Standard | Sehr angenehm: das Gerät sagt selbst, wo was steht. Die Firmware sucht die Kennung „SunS" und liest dann die Liste der verfügbaren „Modelle". |
| **Deye** | FC03, eigenes Register-Layout | Kein Standard. Die Adressen mussten von Hand ermittelt werden. Gelesen wird in zwei Blöcken (ab 586 und ab 644), weil einzelne Abfragen zu langsam wären. |
| **Eltako** | FC04, Werte als int32 | Zähler der Baureihen DSZ15DZ und DSZ16DZ(E). |

### Die Falle mit dem Eltako-Zähler

Das ist ein Fehler, in den man leicht tappt, deshalb ausführlich:

Es gibt einen extrem verbreiteten Zähler namens Eastron SDM630. Der legt seine Gesamtleistung in Register `0x0034` ab, als **Fließkommazahl** (float32, verteilt auf zwei Register).

Der Eltako-Zähler legt seine Gesamtleistung in **dasselbe Register** — aber als **ganze Zahl** (int32).

Dieselbe Adresse, dieselbe Länge, komplett andere Bedeutung der Bits. Liest man das eine als das andere, kommen keine Fehlermeldungen, sondern schlicht Unsinn heraus: `nan` (keine Zahl) oder gigantische Werte.

Genau deshalb muss man den Hersteller **von Hand** einstellen, und es gibt keine automatische Erkennung. Sie wäre nicht zuverlässig möglich.

### Was SunSpec für uns tut

Bei Fronius-Geräten ist es viel einfacher, weil SunSpec ein selbstbeschreibender Standard ist. An einer festen Stelle steht die Kennung „SunS", danach eine Liste von Blöcken mit Nummern:

| Modell-Nummer | Inhalt |
| --- | --- |
| 101–103 (oder 111–113) | Wechselstrom-Leistung des Wechselrichters |
| 124 | Batteriespeicher — vor allem der Ladezustand |
| 160 | die einzelnen Solar-Stränge (MPPT) |
| 201–204 (oder 211–214) | ein angeschlossener Stromzähler, etwa der Fronius Smart Meter unter Slave-ID 240 |

Die Firmware läuft diese Liste **einmal** ab und merkt sich, wo was steht. Vorher wurde die Liste für jeden einzelnen Wert bei jeder Abfrage neu durchsucht — das waren 50 bis 100 Modbus-Zugriffe pro Runde, und alles war entsprechend langsam.

### Leistung je Phase — und warum sie berechnet wird

Für die Frage, ob sich im Haus eine Phasenschieflast aufbaut, braucht man die Einspeisung je Phase. SunSpec hat dafür im Wechselrichter-Modell aber **keine Wirkleistung je Phase** — nur die Summe. Was es je Phase gibt, ist Strom und Spannung:

| | Ganzzahl-Modelle 101–103 | Float-Modelle 111–113 |
| --- | --- | --- |
| Strom L1…L3 | Offset 1…3, Skalierung bei 4 | Offset 2, 4, 6 |
| Spannung L1…L3 (gegen N) | Offset 8…10, Skalierung bei 11 | Offset 14, 16, 18 |
| Leistung (Summe) | Offset 12, Skalierung bei 13 | Offset 20 |

Die Spalten L1…L3 in der Gerätetabelle sind daher **U × I**, also Scheinleistung. Ein PV-Wechselrichter arbeitet nahe cos φ = 1, der Unterschied ist entsprechend klein. An diesem Gerät gemessen, gegen die Wirkleistung, die der Wechselrichter selbst meldet:

```text
          L1       L2       L3 |  Summe    gemeldet   Abweichung
Ost      997      991      996 |   2984      2989       -0,17 %
West      61       61       61 |    183       184       -0,54 %
Süd       80       80       80 |    240       241       -0,41 %
```

Das kostet einen zusätzlichen Lesezugriff pro Abfrage. Er ist nach demselben Muster gebaut wie der Eltako-Phasenblock: schlägt er fehl, bleibt der letzte Schnappschuss stehen und altert von selbst aus — die Summenleistung, die ins Energiemodell geht, ist längst gelesen und der Poll scheitert nicht.

## Rollen: wofür ist der Wert gut?

| Rolle (so heißt sie im Gerät) | Füttert | Erklärung |
| --- | --- | --- |
| `Netz-Zaehler` | den Netz-Kreis | Der Zähler am Hausanschluss. Das ist der wichtigste Wert überhaupt, weil er auch in die Regelung eingeht. |
| `Erzeugungs-Zaehler` | den Solar-Kreis | Ein Zähler, der nur die Erzeugung misst. |
| `Wechselrichter` | den Solar-Kreis (+ Akku) | Bei einem Hybrid kommen Batterieleistung und Ladezustand dazu. |
| `Batterie` | den Akku-Kreis | Ein eigenständiger Speicher. |
| `Deye-AC-Zaehler` | die Deye-Leistung | Ein Zähler direkt vor dem Deye-Wechselrichter. |

> [!NOTE]
> Diese Namen erscheinen im Gerät genau so — ohne Umlaut. Warum, steht im [Glossar](Glossar#die-rollen-im-energiemodell).

### Zwei Netz-Zähler: welcher regelt?

Es dürfen mehrere Geräte die Rolle `Netz-Zaehler` haben, zum Beispiel der Eltako DSZ16 und der Fronius Smart Meter, den der Symo Hybrid ohnehin am Hausanschluss hat. Genau **einer** davon ist der aktive Netz-Zähler. Nur sein Wert ist der Netzwert, und zwar überall: in der Zähler-Emulation, auf die der Deye regelt, im SLS-Schutz, im Netz-Kreis und im Energiemanager. Die anderen werden weiter gelesen und in der Gerätetabelle gezeigt, gehen aber nirgends ein. Zwei Zähler wechseln sich also nie im Regelkreis ab.

Welcher aktiv ist, legt der Schalter **Regelt Deye** im Gerätedialog fest ([Einstellungen](Einstellungen)). Im Web geht es unter „Einstellungen" → „Netzzähler für die Regelung" mit der Auswahl **Der Deye regelt auf**, per API mit `POST /api/meter/src?idx=N` (N = Platz in der Geräteliste, ab 0; `GET` geht in dieser Version noch, ist aber abgekündigt). Ist der Schalter bei keinem Gerät an, oder ist das markierte Gerät ausgeschaltet, gilt der erste eingeschaltete Netz-Zähler der Liste. So verhielt sich die Firmware schon vor dieser Wahl, ein Update ändert also nichts. Das Feld belegt das bisher freie Füllbyte des Gerätedatensatzes. Die Speichergröße bleibt gleich, alte Sicherungen passen weiter.

Beim Umschalten wird nichts neu geladen: alle Netz-Zähler werden ohnehin laufend gelesen. Der Netzwert gilt nur so lange als ungültig, bis der neue Zähler seinen nächsten Wert geliefert hat, normalerweise unter einer Sekunde.

### Zwei Zähler vergleichen, bevor man umschaltet

Vor einem Zählertausch lassen sich die Netz-Zähler nebeneinander beobachten, ohne dass sich an der Regelung etwas ändert. Jeder eingeschaltete Netz-Zähler (bis zu drei) wird ohnehin gelesen; seine Werte werden zusätzlich in Abschnitten von 2 Sekunden über die letzten zehn Minuten abgelegt. Zwei Messwerte im selben Abschnitt gelten als zeitgleiches Paar.

```bash
curl -s http://<ip-des-geräts>/api/meter/compare
```

| Feld | Bedeutung |
|---|---|
| `ctrl` | Platz des Zählers, auf den der Deye regelt (−1 = keiner) |
| `mqtt_energy` | Platz des Zählers, dessen Zählerstände über MQTT an Home Assistant gehen: der erste eingeschaltete **Eltako** mit Rolle Netz (−1 = keiner). Das kann ein anderes Gerät sein als `ctrl`; `same` sagt, ob es dasselbe ist |
| `meters[]` | die verglichenen Zähler |
| `pairs[]` | je Zählerpaar `a`/`b` (Plätze in der Geräteliste) die Auswertung |
| `pairs`, `pairs_ph` | Abschnitte, in denen beide eine Summe bzw. beide ihre Phasen geliefert haben |
| `diff_w`, `absdiff_w` | mittlere Abweichung b − a und ihr mittlerer Betrag, in Watt; unter `phase[]` dasselbe je Phase |
| `sign` | Abschnitte, in denen die beiden im Vorzeichen widersprechen (nur gezählt, wenn beide klar von null weg sind: 100 W in der Summe, 50 W je Phase) |
| `miss_a`, `miss_b` | Aussetzer: Abschnitte ohne Messwert dieses Zählers |

So liest man es: Ein verkehrt angeschlossener Zähler zeigt fast nur Vorzeichen-Widersprüche in der Summe. Zwei vertauschte Phasen zeigen eine kleine Abweichung in der Summe und große in genau zwei Phasen. Aussetzer nur bei einem Zähler sprechen gegen ihn als Regelzähler. Der laufende Abschnitt wird nicht mitgezählt, und nach dem Speichern der Geräteliste beginnt der Vergleich neu. `available` ist `false`, solange weniger als zwei Netz-Zähler eingeschaltet sind.

Den Fronius Smart Meter legt man so an: Hersteller Fronius, Rolle „Zähler am Netzübergabepunkt", IP des Symo Hybrid, Slave-ID 240. Er teilt sich die Verbindung mit dem Wechselrichter an derselben IP. Aus seinem SunSpec-Zählermodell liest die Firmware in **einem** Zugriff die Summe und die Wirkleistung je Phase (WphA…C), dazu Strom und Spannung. Beide Zähler zählen Bezug positiv und haben dieselbe Phasenreihenfolge.

### Damit beide Zähler gleich gut regeln

Der Deye regelt jede Phase einzeln und stellt etwa einmal pro Sekunde nach. Dafür braucht er vier Dinge, die am 2026-12-16 der Reihe nach gefehlt haben:

* **Echte Phasenwerte.** Bekommt er auf allen drei Phasen dieselbe Zahl (Summe ÷ 3), sieht er nicht, wenn seine Phasen auseinanderlaufen: gemessen 9 kW auf L2 gegen −1,5 kW auf L1/L3 bei ausgeglichener Summe. Deshalb gehen die Phasen beider Zähler an den Deye.
* **Frische Werte.** Die Emulation gibt einen Netzwert höchstens 4 s lang weiter (`MB_CTRL_MAX_AGE_MS`), danach 0 W („halten“). Vorher waren es 12 s: zwei ausgebliebene Antworten des ZGW, und der Deye lud auf einen stehenden Einspeise-Wert bis 7,5 kW hoch. Die 4 s zählen ab dem **Empfang der Leistungsantwort**, nicht ab dem Ende der Geräteabfrage: der Regelwert wird veröffentlicht, sobald die Summe da ist — bevor ein getrennter Phasenblock oder die Energiezähler gelesen werden. Früher bekam ein Wert, der drei Sekunden auf den Zählerabruf wartete, erst danach das Alter null.
* **Phasen ersetzen nie eine neuere Summe.** Fehlt der Phasenblock einer Messung (Lesefehler, unplausibler Wert), liegt noch der der vorigen vor. Der gewann früher: seine Summe ging an den Deye, obwohl die neue Gesamtleistung schon bekannt war. Jetzt gilt: Phasen aus derselben Messung wie die Summe gehen unverändert weiter; ältere Phasen (höchstens 4 s) werden gleichmäßig so verschoben, dass sie die **neue Summe** ergeben — die Aufteilung ist dann geschätzt und so gekennzeichnet (`/api/meter` → `served.est`, auf `/deye` „Phasen geschätzt“); ohne brauchbare Phasen Summe ÷ 3.
* **Eine eigene Verbindung für den Zähler.** Der Fronius Smart Meter teilt die IP mit dem Wechselrichter. Hing er an dessen Verbindung, kam er nur alle 3–4 s dran. Geräte, die in die Regelung gehen, bekommen jetzt je Adresse eine eigene Verbindung und werden etwa jede Sekunde gelesen.
* **Dämpfung für den späten Zähler.** Der Fronius-Wert liegt rund 2,5 s hinter dem des Eltako (Kreuzkorrelation beider Zähler). Mit der vollen Abweichung schwingt der Deye darauf in Sekunden auf. Beim Fronius-Zähler meldet die Emulation deshalb nur 20 % der Abweichung vom Sollwert (`MB_SLOW_GAIN_DEFAULT_PCT`). Null bleibt null, der Deye landet am selben Punkt, nur in kleineren Schritten (etwa 15 s nach einem Lastsprung). Zum Abstimmen: `GET /api/meter/src?gain=NN` (5–100 %, bis zum Neustart).

Vergleich im selben Lauf, je 3 Minuten, Netzleistung am Eltako gemessen: Eltako als Regelzähler Streuung 106–214 W, Fronius als Regelzähler 93 W (20 %) und 114 W (30 %).

Eine ausgebliebene Antwort führt nicht mehr zum Neuaufbau der Verbindung: es wird auf derselben Verbindung noch einmal gefragt, erst nach drei Fehlschlägen in Folge wird neu verbunden. Der Eltako wird in einem Zugriff gelesen (Register 0…53), das ZGW antwortet damit in rund 100 ms statt 750 ms.

## Ein Hybrid rechnet anders

Das ist ein Punkt, an dem man leicht falsche Zahlen bekommt.

Ein normaler Solar-Wechselrichter macht aus Sonnenstrom Wechselstrom. Was er abgibt, *ist* die Solarleistung. Fertig.

Ein Hybrid-Wechselrichter hat aber zusätzlich eine Batterie. Was er abgibt, ist:

```text
abgegebene Leistung  =  Solarleistung  +  was die Batterie beisteuert
```

Wenn die Batterie gerade entlädt, ist die abgegebene Leistung also **größer** als die Solarleistung. Würde man einfach die abgegebene Leistung als „Solar" anzeigen, hätte man an einem trüben Abend plötzlich 4 kW Sonnenstrom — obwohl die Sonne längst weg ist und in Wahrheit die Batterie arbeitet.

Die Firmware erkennt einen Hybrid daran, dass er **SunSpec-Modell 124** anbietet (den Speicher-Block) **und** dieses Modell mindestens einmal einen Ladestand geliefert hat. Das merkt sie sich für das Gerät. Dann rechnet sie:

* **Solar** = die Gleichstromleistung der Module (Modell 160) — reine Erzeugung
* **Batterie** = abgegebene Leistung − Solarleistung (positiv = entladen, negativ = laden)

Fehlt Modell 124, ist es ein normaler Wechselrichter: Solar = abgegebene Leistung, keine Batterie. Dasselbe gilt für ein Gerät, das Modell 124 zwar anbietet, aber nie einen Ladestand liefert (ein Wechselrichter ohne angeschlossenen Speicher).

Früher entschied sich das bei jeder Abfrage neu, je nachdem, ob das Lesen des Ladestands gerade gelang. Schlug nachts nur dieser eine Zugriff fehl, während der Speicher 2 kW lieferte, standen 2 kW Solarerzeugung im Energiemodell. Jetzt bleibt ein Hybrid ein Hybrid, und bei einem Teilausfall wird nur gebucht, was sich noch belegen lässt:

| Es antwortet | Solar | Batterieleistung |
|---|---|---|
| Wechselstrom- und Gleichstromseite | Gleichstromleistung | Differenz |
| nur die Gleichstromseite | Gleichstromleistung | unbekannt |
| nur die Wechselstromseite | unbekannt | unbekannt |

„Unbekannt“ heißt: kein Solarwert bzw. kein Hausverbrauch in dieser Runde, `--` statt einer Zahl. In der Geräteliste steht dann „unbekannt“, auf der BYD-Kachel „Leistung ?“ statt „idle“, und die [Kalibrierung der Solarprognose](Energiemanager) lässt den Zeitraum aus. Solange ein Gerät mit Modell 124 noch keinen Ladestand geliefert hat (direkt nach einem Neustart), wird höchstens die Gleichstromleistung als Solar gebucht, wenn die Wechselstromseite deutlich mehr abgibt. Fällt in dieser Phase auch das Lesen der Gleichstromseite aus, ist der Solarwert der Runde unbekannt: die Wechselstromleistung allein wurde dort früher noch als Solar gebucht. Nur ein Gerät, das gar kein Gleichstrom-Modell (160) hat, wird weiter wie ein einfacher Wechselrichter behandelt.

## Alle gleichzeitig fragen, nicht der Reihe nach

Ein naives Programm würde alle Geräte hintereinander abfragen. Das Problem: manche Wechselrichter-Datenlogger antworten sehr langsam — manchmal über eine Sekunde. In der Zeit wartet alles andere, auch der wichtige Netzzähler.

Deshalb bekommt hier **jede IP-Adresse ihren eigenen Programmteil** (Task), der unabhängig von den anderen fragt. Ein weiterer Programmteil, der Aggregator, sammelt die Ergebnisse alle 800 Millisekunden ein und rechnet daraus das Gesamtbild.

```mermaid
flowchart LR
    W1["Task für IP 1<br/>Netzzähler · Priorität 3"] --> AG
    W2["Task für IP 2<br/>Solar · Priorität 2"] --> AG
    W3["Task für IP 3<br/>Solar · Priorität 2"] --> AG
    RTU["Zweidrahtleitung<br/>Priorität 5"] --> AG
    AG["Aggregator<br/>alle 800 ms"] --> UI["Bildschirm"]
    AG --> MQ["MQTT"]
```

Die Prioritäten sind bewusst so gewählt:

| Was | Priorität | Begründung |
| --- | --- | --- |
| Regelpfad (Zweidrahtleitung) | 5 | darf nie warten — hier hängt der Wechselrichter dran |
| Bildschirm und Touch | 4 | soll sich flüssig anfühlen |
| Task mit dem Netzzähler | 3 | wichtiger als Solar, weil der Wert in die Regelung geht |
| alle anderen Tasks | 2 | dürfen warten |

Der Grundsatz dahinter: **die Bedienung darf nicht ruckeln, weil ein Datenlogger hängt — und die Regelung darf nicht warten, weil der Bildschirm zeichnet.**

Die Verbindungen bleiben übrigens offen, statt für jede Abfrage neu aufgebaut zu werden. Das spart pro Abfrage einige Millisekunden und viele Netzwerkkanäle.

### Mehrere Geräte an einer IP

Ein Fronius-Datenlogger kann mehrere Geräte beherbergen: den Wechselrichter unter Slave-ID 1 und einen Smart Meter unter 240 — dieselbe IP, dieselbe Verbindung. Solche Geräte teilen sich deshalb einen Programmteil, der sie nacheinander über **eine** Verbindung abfragt (viele Datenlogger erlauben ohnehin nur eine).

Zwei Regeln halten das gutartig:

* **Wer in die Regelung geht, wird zuerst gefragt.** Netzzähler- und Deye-Zähler-Rollen kommen in jeder Runde vor allen anderen dran.
* **Ein stummes Gerät blockiert seine Mitbewohner nicht.** Antwortet eines nicht, wird die Verbindung verworfen, sofort neu aufgebaut und mit dem nächsten Gerät weitergemacht. Früher brach die ganze Runde ab: schaltete der Wechselrichter abends ab, wurde der Smart Meter an derselben IP nie mehr gelesen — die ganze Nacht. Neu aufgebaut wird dabei immer, denn nach einem Zeitablauf kann die verworfene Antwort noch unterwegs sein und würde sonst dem *nächsten* Gerät zugeordnet.

Scheitert auch der Verbindungsaufbau, gelten die restlichen Geräte der Runde als nicht erreichbar und es wird 3 Sekunden gewartet, statt im Sekundentakt anzuklopfen.

### Ein Gerät, das schweigt, verschwindet aus dem Bild

Der letzte gelesene Wert eines Geräts blieb früher für immer im Gesamtbild stehen. Der Effekt: nachts zeigte die Solaranzeige weiter die Leistung von 20:14 Uhr. Ein Beitrag zählt jetzt nur, solange sein Gerät auch antwortet — nach dem Dreifachen seines Abfrageintervalls, mindestens aber 15 Sekunden, fällt er heraus, und der Kreis auf dem Bildschirm zeigt „--" statt einer Zahl, die niemand mehr gemessen hat.

Das gilt **je Größe**, nicht nur für das Gerät: PV, Haus, Netz, Deye-Leistung, Deye-SoC, BYD-Leistung und BYD-SoC werden in jeder Runde einzeln bewertet und sind ohne Quelle „kein Wert“ — auf dem Display `--`, in `/api/live` und im MQTT-Zustand `null`, im Lastprofil und im Verlauf eine Lücke. Vorher blieb etwa der BYD-Ladestand des ausgefallenen Fronius stehen, solange irgendein anderes Gerät (der Eltako) noch antwortete, und Energiemanager, Akkukosten und Home Assistant rechneten damit weiter. Auch die Kacheln werden jetzt in jeder Runde gesetzt oder geleert — also auch dann, wenn gar kein TCP-Gerät mehr verbunden ist oder nur der Deye über RS485 eingerichtet ist.

Der Regelwert für die Zähler-Emulation ist davon unberührt: er hat seine eigene Quelle und seine eigene Altersgrenze (siehe [Frische-Garantie](#die-frische-garantie)).

## Wie der Hausverbrauch berechnet wird

Der Hausverbrauch wird **nicht gemessen** — dafür bräuchte man einen weiteren Zähler. Er wird ausgerechnet:

```text
Haus  =  Solar  +  Akku  +  Netz
```

Alle Vorzeichen so gedacht: *positiv = fließt in die Hausverteilung hinein*.

Ein Beispiel: Solar liefert 6,9 kW, die Akkus laden mit zusammen 3,6 kW (also −3,6), und 0,6 kW gehen ins Netz raus (also −0,6):

```text
6,9  +  (−3,6)  +  (−0,6)  =  2,7 kW Hausverbrauch
```

Genau das zeigt der Screenshot auf der Startseite.

Wenn eine Quelle fehlt, gibt es Ersatzwege: ist ein Deye eingerichtet, liefert der notfalls seine eigenen Messwerte für Solar und Netz. Fehlt beides, wird direkt sein gemessener Hausverbrauch genommen.

Beim Deye am RS485 werden drei Fälle getrennt: **kein Master eingerichtet** (es gibt keinen solchen Summanden), **Messung ausgefallen** (der Deye antwortet nicht, oder sein letzter Wert ist älter als 20 Sekunden) und **0 W gemessen**. Nur im mittleren Fall fehlt etwas. Früher ging ein ausdrücklich ausgefallener Wert mit 0 W in die Summe ein: bei 2 kW Solar, 1 kW Netzbezug und 3 kW Entladung wurden aus 6 kW Hausverbrauch plötzlich 3 kW. Misst ein eigener Zähler vor dem Deye dessen Leistung, wird der RS485-Wert dafür nicht gebraucht, und der Ausfall bleibt ohne Folgen für die Summe.

Fehlt dagegen die Leistung eines **Akkus**, der in dieser Konfiguration schon geliefert hat (der Hybrid mit dem BYD antwortet nicht oder nur zum Teil, der Deye am RS485 schweigt), wird kein Hausverbrauch ausgegeben: der Summe fehlte sonst stillschweigend ein Summand, und das Lastprofil würde daraus lernen. 

### Mehrere Solarquellen: Summe, Nacht oder nur ein Teil

Jeder eingeschaltete Fronius-Wechselrichter und jeder Erzeugungszähler ist eine **erwartete** Solarquelle. Liefert eine davon nichts (seit dem Start nie gelesen, verstummt, oder sie antwortet ohne Solarwert), blieb früher einfach die Erzeugung der übrigen als Gesamtwert stehen. Ost 2 kW, West 3 kW, 1 kW Netzbezug ergeben 6 kW Hausverbrauch; fiel nur die Abfrage von West aus, standen bei unveränderter Anlage 3 kW da, und das Lastprofil lernte sie. Eine stumme Quelle wird jetzt eingeordnet:

| Zustand | woran erkannt | Folge |
|---|---|---|
| **Nacht** | die Sonne steht unter dem Horizont; oder sie steht tief (unter 8°) und das Gerät hat sich mit höchstens 100 W verabschiedet; oder es ist ein dunkler Tag: die Quellen, die antworten, liefern alle höchstens 100 W, und dieses Gerät ist nicht unter Last verstummt | zählt als gemessene 0 W |
| **Lücke** | es ist hell (Sonnenstand, oder eine andere Quelle liefert mehr als 100 W) | die Summe ist nur ein **Teil**: kein Solarwert, kein Hausverbrauch (`--`, `null`), das Lastprofil lernt nichts |
| **nicht entscheidbar** | weder Uhrzeit noch Standort bekannt, nie gelesen oder schlafen gegangen, keine andere Quelle zum Vergleich | bleibt wie bisher unberücksichtigt |

Der Sonnenstand kommt aus Uhrzeit und Standort der [Solarprognose](Energiemanager) (Einstellungen → Energiemanager → Standort). Ohne Standort bleibt nur der Vergleich der Geräte untereinander. Der Teilwert geht nicht verloren: `modbus_tcp_status_t.pv_part_w` trägt ihn für Anzeigen, die „mindestens“ sagen wollen; gerechnet und gelernt wird damit nicht. Im Log steht einmal „PV sum is partial“ und bei der Rückkehr „all PV sources accounted for again“. Sobald die Quelle wieder antwortet, gilt sofort wieder die volle Summe.

Grenzen: Ein Wechselrichter, der tagsüber schläft (Schnee, Verschattung), während ein anderer mehr als 100 W liefert, gilt als Lücke. Solange das so ist, gibt es keinen Hausverbrauch. Das ist gewollt: von außen ist er nicht von einem Gerät zu unterscheiden, dessen Netzwerkverbindung ausgefallen ist.

### Warum manchmal `--` dasteht

Sehr bewusste Entscheidung: **wenn eine Quelle wegfällt, zeigt der Kreis `--` statt des letzten bekannten Werts.**

Das sieht erst mal schlechter aus. Es ist aber viel besser, weil ein eingefrorener alter Wert wie ein aktueller aussieht. Man denkt, alles sei in Ordnung, und trifft Entscheidungen auf Basis einer Zahl von vor zwei Stunden. Bei einem System, das in die Regelung eingreift, ist das gefährlich.

### Plausibilitätsprüfung

Jeder Wert wird zweimal geprüft — beim Lesen und beim Zusammenrechnen. Verworfen wird alles, was keine echte Zahl ist oder über **100 kW** liegt. Zum Vergleich: ein 35-Ampere-Hausanschluss schafft etwa 24 kW. Ein Wert über 100 kW ist also mit Sicherheit ein Lesefehler.

Im Protokoll sieht das so aus:

```text
W modbus_tcp: agg: implausible netz 8388608 W skipped
```

Meist steht dahinter das falsche Hersteller-Profil.

## Zeiteinstellungen pro Gerät

| Einstellung | Standard | Bereich | Bedeutung |
| --- | --- | --- | --- |
| Poll-Intervall | 2000 ms | 200 … 60000 ms | wie oft gefragt wird |
| Timeout | 500 ms | 100 … 10000 ms | wie lange auf Antwort gewartet wird |

Bei den eigentlichen Leseoperationen gilt eine Untergrenze von 2 Sekunden, egal was eingestellt ist — einfach weil manche Datenlogger so langsam sind und man sonst nie eine Antwort bekäme.

## Die Frische-Garantie

Das ist die wichtigste Funktion im ganzen Programm. Sie heißt `modbus_tcp_grid_w_fresh()` und beantwortet die Frage: *„Wie hoch ist die Netzleistung — aber nur, wenn du es wirklich weißt?"*

Sie gibt nur dann einen Wert heraus, wenn er innerhalb einer vorgegebenen Zeitspanne wirklich von einem Zähler gelesen wurde. Sonst sagt sie „nein". „Nein" kommt in drei Fällen: kein Netzzähler eingerichtet, der Wert ist zu alt, oder es wurde gerade umkonfiguriert und noch nichts gelesen. Die Zeitspanne gibt der Aufrufer vor: **4 Sekunden** für die Zähler-Emulation (`MB_CTRL_MAX_AGE_MS`), **12 Sekunden** für den SLS-Exportschutz (`MB_GRID_MAX_AGE_MS`). Wie alt der Wert gerade ist, sagt `modbus_tcp_grid_age_ms()`; daraus leitet sich die Meldung „Regelzähler veraltet“ ab ([Modbus-RTU](Modbus-RTU#ist-der-regelzähler-veraltet-fünf-zustände)).

**Regelwert und Anzeigewert sind zwei verschiedene Zahlen.** Auf dem Bildschirm darf ein Ersatzwert stehen, damit der Netz-Kreis nicht leer bleibt — in die Regelung darf er nicht. Der wichtigste Fall: der Deye hat einen eigenen Stromwandler und meldet dessen Messwert in Register 619. Der sah wie ein prima Netzwert aus, ist aber genau die Zahl, die unsere eigene Emulation ihm eine Sekunde vorher geschickt hat. Wer damit regelt, hat einen Kreis gebaut, der sich selbst füttert. Deshalb: Register 619 wird angezeigt, aber `modbus_tcp_grid_w_fresh()` liefert ausschließlich Werte von einem Gerät mit der Rolle `Netz-Zaehler`. Ist keines eingerichtet, sagt die Funktion „nein" — und im Log steht beim Start `no device has role 'Netz-Zaehler'`.

> [!WARNING]
> **Alles, was den Wechselrichter steuert, muss über diese Funktion gehen und bei „nein" die Finger stillhalten.** Ein Regelkreis, der auf eine eingefrorene Zahl reagiert, dreht immer weiter auf — er sieht ja keine Wirkung. Hier hat das einmal 15 kW Einspeisung erzeugt. Die ganze Geschichte: [Fehlersuche](Fehlersuche#die-15-kw-geschichte).

Aus dem gleichen Grund wird der Netzwert nach jedem Speichern der Geräteliste absichtlich für ungültig erklärt, bis wieder frisch gelesen wurde.

**Antworten aus der alten Geräteliste zählen nicht.** Eine Abfrage kopiert die Geräteliste, wartet auf das Gerät und kommt zurück. Wurde die Liste inzwischen gespeichert (andere IP auf demselben Platz, Vorzeichen umgekehrt), beschreibt ihre Antwort ein Gerät, das so nicht mehr eingerichtet ist. Jede Neukonfiguration erhöht deshalb eine Versionsnummer; ein Ergebnis wird nur übernommen, wenn es unter der aktuellen Version gelesen wurde — das gilt für den Regelwert, die Phasen, die Zählerstände und die gemerkte SunSpec-Aufteilung. Bis zur ersten passenden Antwort bleibt die Emulation in der Überbrückung (0 W). Im Log: `answer belongs to the previous device configuration -- dropped`.

## Wie die Einstellungen gespeichert werden

Die Geräteliste liegt als Datenblock im NVS-Speicher. Damit ein Update nicht alle Einstellungen zerstört, gilt eine Regel: **neue Felder werden immer nur hinten angehängt, nie dazwischen eingefügt.** Dann kann ein alter Datenblock einfach weiterverwendet werden — die neuen Felder sind dann eben leer.

Als das Feld für den Anzeigenamen dazukam, wurde der Datensatz größer. Für den alten Stand (42 Byte pro Eintrag) gibt es deshalb einen einmaligen Umzugspfad beim Laden.

## Werte von außen abfragen

```bash
curl -s http://<ip-des-geräts>/api/devices
```

```json
[{"name":"","ip":"10.0.0.18","slave":1,"mfr":"Eltako","role":"Netz-Zaehler",
  "conn":1,"pv":0,"w":-685,"soc":0},
 {"name":"Ost","ip":"10.0.0.30","slave":1,"mfr":"Fronius","role":"Wechselrichter",
  "conn":1,"pv":690,"w":0,"soc":0}]
```

Die Zahlen `pv`, `w` und `soc` beginnen bei 0 und sagen allein nicht, ob gemessen wurde. `GET /api/meter` liefert deshalb je Gerät drei Wahrheitswerte: `pv_ok` (Solarleistung gemessen), `bat_ok` (Akkuleistung gemessen) und `soc_ok` (Ladestand gemessen, auch 0 % ist ein Wert). Ein Hybrid mit 65 % Ladestand, dessen Gleichstromseite gerade nicht lesbar war, hat `soc_ok: true` und `bat_ok: false`; „Akku 0 W“ wäre dort falsch. Scheitert nur das Lesen des Ladestands, ist es umgekehrt. Ein Netz-Zähler hat alle drei auf `false`, sein Wert steht in `ptot`. Ohne Verbindung (`conn` 0) sind alle drei `false`.

**Hat das Gerät überhaupt einen Akku?** Das sagt ein eigener Wahrheitswert, `bat_has`, in `/api/meter` und `/api/devices`. Er beschreibt die **Ausstattung**, nicht die Messung der letzten Runde: ein Gerät mit der Rolle `Batterie` hat immer einen Akku; ein Wechselrichter erst, wenn er ihn gezeigt hat (ein Fronius, dessen Speichermodell einen Ladestand geliefert hat; ein Deye über TCP mit messbarer Akkuspannung ab 10 V oder einem Ladestand über 0 %); ein Zähler nie. Antwortet das Gerät nicht mehr, bleibt `bat_has` stehen. Nach dem Start oder einer Änderung der Geräteliste muss ein Wechselrichter seinen Akku erst wieder zeigen. Die Gerätetabelle auf `/deye` zeigt die Akku-Angabe nur danach: ein leerer, ruhender Hybridakku erscheint als „Akku 0 W · 0 %“ (früher verschwand die Zeile), ein Hybrid, dessen Akkuteil nicht antwortet, als „Akku – · –“, ein reiner PV-Wechselrichter ganz ohne Akku-Angabe (früher bekam er eine leere). Zusätzlich liefert `/api/meter` je Gerät `last`: welche der drei Größen die letzte **beantwortete** Runde gemessen hat (Bit 0 PV, Bit 1 Akkuleistung, Bit 2 Ladestand). Damit zeigt die Tabelle bei einem verstummten Gerät den letzten Stand gedämpft an („zuletzt: …“) und für nicht gemessene Größen einen Strich.

**Ladestand des Deye über TCP.** Register 588 zählt nur als Ladestand, wenn es 0 bis 100 enthält. `0xFFFF` oder 101 ist „kein Wert“: `soc_ok` ist dann `false`, der Deye-Ladestand im Energiefluss ist leer (`null`), Leistung und PV derselben Antwort bleiben gültig. Früher ging der Rohwert 65535 als Ladestand weiter.

`conn` ist 1, wenn das Gerät antwortet. Dieselben Angaben zeigt auch das Fenster, das aufgeht, wenn du auf dem Hauptbildschirm den Solar-Kreis antippst.
