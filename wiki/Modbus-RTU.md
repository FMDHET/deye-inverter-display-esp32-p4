# Modbus-RTU — die Zweidrahtleitung zum Deye

Auf dieser Seite geht es um die zwei RS485-Busse, also die direkte Kabelverbindung zum Deye-Wechselrichter. Und um den Kern des ganzen Projekts: den gefälschten Stromzähler.

Wenn dir „Master", „Slave" oder „RS485" nichts sagen: [Glossar](Glossar#wie-geräte-miteinander-reden).

## Zwei Leitungen, zwei Aufgaben

Der Deye hat zwei getrennte Anschlüsse, und wir benutzen beide:

| Bus | Wir sind … | Was wir tun |
| --- | --- | --- |
| **Master** | der Fragende | Wir fragen den Deye nach seinem Ladezustand (Register 588) und der Akkuleistung (Register 590). Über diesen Weg schreiben wir auch Befehle. |
| **Slave** | der Antwortende | Wir geben uns als Stromzähler aus und beantworten die Fragen, die der Deye an seinen Zähler stellt. |

Welcher der beiden Busse welche Rolle hat, ist eine Einstellung und keine Frage der Verkabelung. Einstellbar sind Rolle, Slave-ID und Baudrate (4800 bis 38400, üblich 9600).

## Der gefälschte Zähler — ausführlich

### Was der Deye eigentlich will

Der Deye hat ein einfaches Ziel: **am Hausanschluss soll möglichst genau null Watt fließen.** Kein Strom kaufen, keinen Strom verschenken. Um zu wissen, ob er das erreicht, braucht er eine Messung. Dafür hat er den Zähler-Anschluss.

Er fragt dort ständig: „Wie viel fließt gerade?" Bekommt er „+500 Watt" (also Bezug), erhöht er seine Leistung. Bekommt er „−500 Watt" (also Einspeisung), nimmt er zurück. Ein klassischer Regelkreis.

### Was wir daraus machen

An diesem Anschluss hängt kein echter Zähler, sondern unser Display. Und das antwortet nicht mit dem echten Wert, sondern mit:

```text
Antwort  =  echter Netzwert  −  Wunschwert
```

Der Wunschwert kommt vom Schieber links auf dem Hauptbildschirm: **−1000 bis +1000 Watt**, in 50-Watt-Schritten.

Rechnen wir es durch. Du stellst `−350 W` ein („bitte 350 Watt einspeisen"):

| Situation | echter Wert | wir melden | Deye denkt | Deye macht |
| --- | --- | --- | --- | --- |
| Start | 0 W | +350 W | „ich beziehe Strom!" | dreht auf |
| unterwegs | −200 W | +150 W | „noch nicht genug" | dreht weiter auf |
| Ziel | −350 W | 0 W | „perfekt" | hält |

Am Ende steht der echte Wert bei genau −350 Watt. Der Deye ist zufrieden, weil er glaubt, bei null zu sein.

Das Schöne daran: wir müssen **keine einzige Einstellung im Deye ändern** und keine undokumentierte Schnittstelle benutzen. Wir nutzen nur seinen eigenen Regelkreis — mit einem Offset in der Wahrnehmung.

### Was wir dafür nachbauen müssen

Der Deye erwartet einen Eastron SDM630. Also müssen wir uns wie einer verhalten: die richtigen Register mit den richtigen Zahlenformaten. Wir beantworten FC03 und FC04, maximal 125 Register pro Anfrage:

| Adresse | Was ein SDM630 dort hat | Was wir hineinschreiben |
| --- | --- | --- |
| `0x0000`, `0x0002`, `0x0004` | Spannung L1, L2, L3 | immer 230 V |
| `0x0006`, `0x0008`, `0x000A` | Strom L1, L2, L3 | Leistung je Phase geteilt durch 230 |
| `0x000C`, `0x000E`, `0x0010` | Leistung L1, L2, L3 | Gesamtwert geteilt durch drei |
| `0x0034` | Gesamtleistung | unser Wert |
| `0x0046` | Netzfrequenz | immer 50 Hz |
| alles andere | | 0 |

Die Werte sind Fließkommazahlen, aufgeteilt auf jeweils zwei Register — genau wie beim Original. Vorzeichen wie beim SDM630: positiv = Bezug, negativ = Einspeisung.

Anfragen mit falscher Slave-ID, unbekanntem Funktionscode oder kaputter Prüfsumme werden stillschweigend verworfen — auch das macht ein echtes Gerät so.

### Und jetzt der wichtige Teil

> [!WARNING]
> Der gefälschte Zähler liefert den echten Messwert **nur, wenn dieser frisch ist** — höchstens **4 Sekunden** alt (`MB_CTRL_MAX_AGE_MS`). Ist er älter, meldet er **0 Watt**. Nicht den letzten bekannten Wert. Null. Und das nur als **Überbrückung**: hält der Ausfall länger als 60 Sekunden an, antwortet der Zähler gar nicht mehr.

Es gibt zwei Altersgrenzen, und sie gehören zu zwei verschiedenen Aufgaben: **4 Sekunden** für die Zähler-Emulation (der Deye stellt jede Sekunde nach und integriert auf einen stehenden Wert), **12 Sekunden** (`MB_GRID_MAX_AGE_MS`) für die Exportbegrenzung am SLS, die nur drosselt und nicht regelt. Früher galten die 12 Sekunden auch für die Emulation; warum das zu lang war, steht unter [Modbus-TCP](Modbus-TCP#damit-beide-zähler-gleich-gut-regeln).

Warum das so gemacht ist, versteht man am besten, wenn man die drei Möglichkeiten vergleicht:

**Möglichkeit 1: den alten Wert weitermelden.** Das klingt harmlos und ist die gefährlichste Variante. Der Deye regelt dann gegen eine Zahl, die sich nicht mehr bewegt. Er dreht auf, sieht keine Reaktion, dreht weiter auf, sieht weiter keine Reaktion — bis er am Anschlag ist. Genau das ist hier passiert: **15 Kilowatt Einspeisung.** Ein toter Sensor in einem laufenden Regelkreis ist schlimmer als gar kein Sensor. Diese Möglichkeit ist und bleibt ausgeschlossen.

**Möglichkeit 2: einfach nicht antworten.** Der Deye wertet ausbleibende Antworten als „Zähler verloren", meldet einen Fehler und schaltet auf seinen eigenen eingebauten Stromwandler um. Unsere Steuerung ist damit weg — aber der Wechselrichter regelt weiter, und zwar gegen eine **echte Messung**.

**Möglichkeit 3: null melden.** Wir antworten weiter, der Zähler gilt als lebendig, kein Fehler. Die Zahl gibt dem Deye nichts zu regeln: „alles im Gleichgewicht, tu nichts." Er hält seinen Zustand, bis wieder echte Daten kommen.

**Gemacht wird 3, dann 2.** Für einen Aussetzer von ein paar Sekunden ist Möglichkeit 3 genau richtig: kein Fehler im Wechselrichter, kein Zappeln, nichts zu tun. Als *Ruhezustand* ist sie es nicht — denn „tu nichts" heißt für den Deye: weitermachen wie bisher. Startet der Router neu, während der Deye mit 5 kW entlädt, hält er diese 5 kW zehn Minuten lang durch, ganz egal was das Haus in der Zeit tatsächlich braucht. Deshalb ist die Null eine **Brücke mit Ablauf**: danach wird geschwiegen, der Deye erkennt den Zählerausfall und rechnet mit seinem eigenen Wandler weiter. Ein sichtbarer Fehler am Wechselrichter ist besser als eine stille Fehlregelung.

Am Gerät gemessen (9. September, Netzzähler absichtlich abgeschaltet): in der Minute Brücke wanderte die Akkuleistung von +56 W auf **−1284 W**, während die Emulation unverändert „0 Watt" meldete — der Deye hält also nicht, er driftet blind. Nach der Stummschaltung ging er auf Betriebszustand 3 (Alarm, Register 500), die Fehlercodes blieben leer, und die Akkuleistung beruhigte sich auf ±200 W: er regelt wieder gegen seinen eigenen Wandler. Als der Zähler zurückkam, sprang der Betriebszustand von selbst auf 2 (Normal) — **es ist nichts zu quittieren.**

Die Länge der Brücke steht unter **Einstellungen → Mod RTU → „Bei Zählerausfall 0 W liefern für"**: unbegrenzt (das alte Verhalten), 30, 60 oder 120 Sekunden. Voreinstellung 60 s. Auf `/deye` im Zähler-Tab steht, in welchem der drei Zustände die Emulation gerade ist; im Log erscheint `grid reading STALE` und, wenn die Brücke abläuft, `meter emulation going SILENT`.

Wenn du an diesem Teil der Software arbeitest: **Möglichkeit 1 darf nie zurückkommen.** Sie ist der Unterschied zwischen einer nützlichen und einer gefährlichen Funktion.

### Ist der Regelzähler veraltet? Fünf Zustände

Die Meldung „Regelzähler veraltet“ richtete sich früher danach, ob die Emulation gerade schweigt. Das wird aber nur aktualisiert, wenn der Deye anfragt, und bei unbegrenzter Überbrückung wird es nie erreicht: ein stundenlang toter Zähler löste nichts aus. `modbus_rtu_grid_feed_state()` geht deshalb direkt vom **Alter des Messwerts** aus, egal ob jemand fragt:

| Zustand | Bedeutung |
|---|---|
| `NONE` | kein Netz-Zähler eingerichtet, es kann nichts veralten |
| `FRESH` | Messwert höchstens 4 s alt |
| `BRIDGED` | veraltet, ein Zähler-Bus antwortet mit 0 W (innerhalb der Überbrückung, oder dauerhaft bei „unbegrenzt“) |
| `SILENT` | länger veraltet als die Überbrückung, der Zähler-Bus schweigt absichtlich, der Deye regelt nach seinem eigenen Wandler |
| `STALE` | veraltet, und kein Bus emuliert einen Zähler: es regelt niemand darauf |

Alles außer `NONE` und `FRESH` heißt „veraltet“. Dazu gibt es das Alter des letzten Messwerts in Millisekunden; nach einem Zählerwechsel, solange der neue Zähler noch nichts geliefert hat, gibt es kein Alter.

## Phasenmanipulation — und warum sie von selbst aufhört

Im Zähler-Tab von `/deye` lässt sich jede Phase einzeln verbiegen, bevor sie an
den Deye geht: Versatz in Watt, fester Wert, oder Skalierung in Prozent. Das ist
das einzige Werkzeug hier, das dem Wechselrichter **absichtlich falsche Zahlen**
schickt — zum Ausprobieren, wie er auf eine Schieflast reagiert, oder um eine
Phase gezielt zu belasten.

Genau deshalb hat es zwei Bremsen:

* **Nach zwei Stunden schaltet es sich ab** (`MB_MANIP_MAX_S`, dieselbe Dauer wie
  beim erzwungenen Akku-Modus). Im Log steht dann `phase manipulation ran for
  120 min -- switched OFF`.
* **Ein Neustart schaltet es ab.** Die Manipulation lebt nur im Display; sie nach
  einem Stromausfall oder Update unbeaufsichtigt weiterlaufen zu lassen hieße,
  den Wechselrichter still weiter anzulügen. Die eingestellten Werte bleiben
  erhalten, nur der Hauptschalter fällt — Wiedereinschalten ist ein Tipp.

Solange sie aktiv ist, steht es auf dem **Hauptbildschirm**, mit Restzeit. Vorher
war das nirgends zu sehen.

## Der Master-Bus

Der Master fragt den Deye regelmäßig ab. Zwischen diesen Abfragen stellt er den Bus für Einzelaufträge bereit — etwa wenn das [Register-Werkzeug](Web-Mirror#register-werkzeug-deye) im Browser etwas lesen will oder wenn ein [Akku-Befehl](Deye-Steuerung) geschrieben wird.

Wichtig ist, dass das **innerhalb** der Bus-Task passiert und nicht direkt von dort, wo der Auftrag herkommt. Auf einer Zweidrahtleitung darf nur einer sprechen. Würden Bildschirm und Poll-Schleife gleichzeitig senden, gäbe es Datensalat.

**Einzelaufträge gehen vor, aber nicht endlos.** Ein Auftrag wird vor der regelmäßigen Abfrage bedient. Kamen ständig Aufträge (das Register-Werkzeug im Browser, ein Client der Modbus-Brücke), kam die Abfrage früher gar nicht mehr dran, und der Ladestand blieb stehen. Ist die Abfrage mehr als 4 Sekunden überfällig, geht jetzt einmal der Akku-Block vor (ein kurzer Lesezugriff), dann der wartende Auftrag.

**Wie alt ist der Ladestand?** `modbus_rtu_deye_soc()` liefert den Ladestand zusammen mit dem Alter seiner **Messung**. Das Alter läuft auf der Uhr seit dem Einschalten und beginnt nur neu, wenn Register 588 wirklich wieder gelesen wurde. Ein fehlgeschlagener Zugriff, eine ausgefallene Abfragerunde oder ein Wert außerhalb von 0…100 % ändern daran nichts. Wer eine Untergrenze überwacht, muss dieses Alter prüfen: ein formal gültiger Wert von vor drei Minuten sagt nichts darüber, wo der Akku jetzt steht. Passend dazu gilt der Deye in `/api/deye/live` und im Statuskopf nur noch als **online**, wenn die letzte erfolgreiche Runde höchstens 10 Sekunden zurückliegt. Früher löschte nur ein ausdrücklicher Lesefehler diesen Status.

**Ein Block, der fehlt, ist kein Messwert.** Die Runde liest erst den Akku, danach Netz, Ausgang und die PV-Eingänge als eigene Blöcke. Fällt nur einer davon aus (oder wird er für einen wartenden Auftrag übersprungen), bleiben seine Zahlen aus der vorigen Runde stehen; `blocks` in `/api/deye/live` sagt, welche Blöcke aus **dieser** Runde stammen. Wer rechnet oder lernt, muss das Kennzeichen prüfen. Die Kalibrierung der [Solarprognose](Energiemanager) tut das jetzt, wenn der Deye als PV-Messquelle eines Feldes eingetragen ist: ohne aktuellen PV-Block ist der Zeitraum eine Lücke. Vorher zählten fünf Minuten mit stehen gebliebenen 4 kW als 0,33 kWh gemessene Erzeugung, solange der Akku-Block noch antwortete.

**Ausgefallen ist nicht 0 W.** Antwortet der Deye nicht, meldet der Master das dem Energiemodell als „Messung ausgefallen“. Das ist etwas anderes als „kein Master eingerichtet“ und als „0 W gemessen“; was daraus für den Hausverbrauch folgt, steht unter [Modbus-TCP](Modbus-TCP#wie-der-hausverbrauch-berechnet-wird).

**Zwei Master, ein Deye.** Beide Busse dürfen Master sein. „Der Deye“ — Registerzugriffe des Register-Werkzeugs und der Akku-Steuerung, die Livewerte, der Akkuwert im Energiefluss — ist aber genau **ein** Bus, der Steuerbus: der eingeschaltete Master mit der niedrigsten Nummer. Früher bedienten beide Bus-Aufgaben denselben Auftrag mit ihrer eigenen Slave-ID; Schreiben und Rücklesen konnten auf verschiedenen Bussen landen. Ein zweiter Master bleibt für die [Modbus-Brücke](Modbus-Bridge) nutzbar, wird von uns aber nicht abgefragt und bekommt nie einen Deye-Schreibzugriff. Welcher Bus es ist, steht in `/api/deye/live` als `bus` (0 = A, 1 = B, −1 = kein Master eingeschaltet).

**Das Steuerziel bleibt beim Auftrag.** Ein Zwangsbetrieb wird in genau einen Wechselrichter geschrieben: Steuerbus und Slave-ID dieses Augenblicks. Solange er läuft oder die Rückkehr zu Normal noch aussteht, sperrt die Akku-Steuerung das Steuerziel. Jede Änderung, die es verschieben würde, wird dann abgelehnt: ein anderer Steuerbus, eine andere Slave-ID oder Baudrate auf dem Steuerbus, dessen Rolle oder Ein/Aus-Schalter, und das Einschalten eines Masters mit niedrigerer Nummer, der Steuerbus würde. Das gilt für die Einstellungen am Display, im Web und für das Einspielen einer Sicherung (dort wird nur der Bereich `mb_rtu` ausgelassen). Alles andere bleibt änderbar: der zweite Bus, die Brücke, die Dauer der Überbrückung. Ohne die Sperre konnte „Normal“ an ein anderes Gerät gehen und als erledigt gelten, während der eigentliche Wechselrichter im Zwangsbetrieb blieb.

**Ziel wählen und sperren ist ein Schritt.** Die Akku-Steuerung fragt das Ziel nicht mehr erst ab und sperrt es danach, sondern holt es mit `modbus_rtu_deye_target_acquire()` in einem Zug: Steuerbus und Slave-ID werden unter derselben Sperre gelesen und gesperrt, unter der auch eine neue Bus-Einstellung geprüft, gespeichert und übernommen wird. Eine Änderung der Slave-ID ist damit entweder vollständig vorher wirksam (der Auftrag gilt dem neuen Gerät) oder sie wird danach abgelehnt; dazwischen gibt es nichts mehr. Ist kein Master eingeschaltet, gibt es kein Ziel und es wird nichts gesperrt. Ein Zwangsauftrag muss dann abgelehnt werden, statt zu warten, bis später irgendein Gerät eingerichtet wird.

**Eine späte Antwort der alten Adresse bleibt alt.** Jede Abfragerunde merkt sich, unter welcher Bus-Einstellung sie gestartet ist (eine Nummer, die bei jeder Änderung an den Bussen weiterzählt). Wird die Slave-ID von A auf B umgestellt, während die Anfrage an A noch unterwegs ist, wird A's Antwort verworfen, und zwar an jeder Stelle, an der ein Ergebnis weitergegeben wird: Akkuwert und Ladestand, Energiezähler, Wirkungsgradkurve und der Livezustand am Ende der Runde. Vorher konnte A's Ladestand (etwa 80 %) als frischer Wert des neuen Geräts erscheinen, das in Wahrheit bei 15 % stand, und eine Entladung „bis 20 %“ bestand damit ihre Startprüfung. Nach dem Wechsel gibt es keinen Ladestand, bis B selbst gemessen wurde. Modbus-TCP arbeitet schon länger so.

**Auch Einzelaufträge wissen, wem sie gelten.** Ein Lese- oder Schreibauftrag (Register-Werkzeug, Akku-Steuerung) bekommt beim Einreihen sein Ziel mit: Steuerbus und Slave-ID, die Nummer der Bus-Einstellung, aus der beide stammen, und eine laufende Auftragsnummer. Gesendet wird nur, solange diese Einstellung noch gilt, und zwar an die Slave-ID aus dem Auftrag, nicht an die, die die Bus-Task gerade in ihrer Kopie hat. Die Antwort geht nur an den Auftrag mit dieser Nummer. Früher konnte nach einem Wechsel der Slave-ID von 1 auf 2 ein **neuer** Leseauftrag für Gerät 2 noch an Gerät 1 gehen, wenn die Bus-Task gerade mit einer vorgezogenen Abfrage nach der alten Einstellung beschäftigt war. Außerdem konnte eine verspätete Antwort beim nächsten wartenden Auftrag landen. Jetzt gilt:

* Wurde die Bus-Einstellung geändert, nachdem der Auftrag eingereiht wurde, endet er mit Fehler **−110** (`MB_DEYE_REQ_ERR_TARGET`), und es geht nichts auf den Bus.
* Kommt die Änderung, während die Antwort unterwegs ist, gibt es ebenfalls −110. Ein Schreibauftrag gilt dann **nicht** als bestätigt; ob er das alte Gerät erreicht hat, ist offen.
* Ist gar kein Master eingeschaltet, endet der Auftrag sofort mit −103, statt drei Sekunden zu warten.
* Ein Auftrag, der während einer vorgezogenen Abfrage für das neue Gerät eingereiht wird, wartet einen Durchgang, bis die Bus-Task die neue Einstellung übernommen hat.

Für Brücken-Aufträge ([Modbus-Brücke](Modbus-Bridge)) gilt dasselbe: Ein Rahmen, der unter einer inzwischen geänderten Bus-Einstellung geparkt wurde oder dessen Bus keine Brücke mehr ist, wird mit −109 beantwortet und nicht gesendet. Auch der Selbsttest bleibt an das Buspaar gebunden, für das er gestartet wurde. Ändert sich die Einstellung vorher, endet er mit „Konfiguration geändert – Test nicht gesendet“.

**Ein Ladestand ist eine Zahl von 0 bis 100.** Enthält Register 588 `0xFFFF` oder einen Wert über 100, ist der Lesezugriff zwar gelungen, einen Ladestand gibt es aber nicht. Der Livedatensatz trägt dann keinen Wert (`bat_soc` NAN, `bat_soc_ok` false), am Display und in `/api/live` steht der Deye-Ladestand leer. Akkuleistung, Spannung, Strom und Temperatur derselben Antwort bleiben gültig. Der zuletzt gemessene gültige Ladestand und sein Alter (`modbus_rtu_deye_soc()`) bleiben unverändert. Früher stand dann 65535 % im Livedatensatz; das lag über jeder Untergrenze und konnte eine Entladestufe freigeben. 0 % und 100 % sind echte Werte.

Die gelesenen Werte gehen ins Energiemodell und haben dort **Vorrang** vor Werten, die über das Netzwerk gekommen sind — die Kabelverbindung ist die verlässlichere Quelle. Aber auch nur so lange, wie sie frisch sind (höchstens 20 Sekunden). Danach verfallen sie, damit der Kreis nicht ewig einen Wert anzeigt, obwohl der Bus längst abgeschaltet ist.

Über denselben Weg lassen sich die Register des Deye auch **vom Netzwerk aus** abfragen: siehe [Modbus-Brücke](Modbus-Bridge).

## Der Selbsttest

Wenn nichts funktioniert, ist die erste Frage immer: liegt es an mir oder am Wechselrichter? Der Selbsttest im Menü „Mod RTU" beantwortet genau das.

Dazu verbindest du die beiden Busse gegeneinander:

```text
Bus A senden     →  Bus B empfangen
Bus A empfangen  ←  Bus B senden
```

Dann schickt der Master-Bus eine Leseanfrage an die Slave-ID des anderen Busses. Der Slave antwortet, der Master prüft die Antwort. Ergebnis: `PASS` oder `FAIL`, mit der gemessenen Laufzeit in Millisekunden.

* **PASS** — Transceiver, Verkabelung zwischen den Bussen und Software sind in Ordnung. Wenn es mit dem Wechselrichter trotzdem nicht geht, liegt es an der Strecke dorthin oder an seinen Einstellungen (Baudrate, Slave-ID, Zählertyp).
* **FAIL** — das Problem ist auf deiner Seite: falsch verdrahtet, Transceiver defekt oder falsche Einstellungen.

## Was der Statuskopf verrät

Oben im Menü „Mod RTU" stehen pro Bus laufende Zähler:

```text
Bus A: Master online   Polls 1384267  Fehler 58   Akku -3073 W / 91 %
Bus B: Slave           Polls 23796193             Netz -106 W
```

So liest man das:

* **Master:** „Polls" sind erfolgreiche Abfragen, dahinter die letzten Werte. Steigt „Polls" nicht, antwortet der Deye nicht.
* **Slave:** „Polls" sind beantwortete Anfragen. Steigt die Zahl nicht, fragt der Deye uns nicht — **oder** die Emulation schweigt absichtlich, weil der Netzmesswert fehlt (siehe unten).

### Anfragen, Antworten, bewusst ausgelassene Antworten

`/api/meter` zählt unter `served` getrennt:

| Feld | Bedeutung |
|---|---|
| `req`, `age` | gültige Anfragen des Deye (unsere ID, FC03/04, Prüfsumme stimmt) und Millisekunden seit der letzten — gezählt direkt nach der Rahmenprüfung, egal ob wir antworten |
| `ans`, `ans_age` | davon beantwortet, und seit wann die letzte Antwort |
| `skip` | davon **absichtlich** nicht beantwortet (`quiet`: Netzmesswert veraltet, Überbrückung abgelaufen) |
| `sent{ok,fresh,p[3],total}` | die letzte Antwort **mit Leistungsregistern**, die wirklich hinausging (`fresh` 0 = es war die 0-W-Überbrückung). Eine Antwort auf eine Spannungs- oder Frequenzabfrage zählt hier nicht, und auch die Angabe „Haltekorrektur gesendet“ der Akku-Sperre wird nur von einer Leistungsantwort erneuert, die der UART angenommen hat. `p`/`total` direkt in `served` sind dagegen eine Vorschau, im Moment der Abfrage neu berechnet |
| `est` | Phasenaufteilung geschätzt, siehe [Modbus-TCP](Modbus-TCP#damit-beide-zähler-gleich-gut-regeln) |

Vorher zählte `req` nur die Antworten. Schwieg die Emulation absichtlich, sah das nach fünf Minuten aus wie ein tauber Bus, und das Display forderte „Gerät stromlos machen“. Dieser Hinweis erscheint jetzt nur noch, wenn der Deye wirklich nicht mehr fragt; fehlt der Netzmesswert, steht dort „Kein Netzmesswert seit … s — der Deye regelt mit seinem eigenen Wandler“. `scripts/health.py` unterscheidet genauso.
* **Fehler:** ein langsam mitwachsender Fehlerzähler ist auf einer Zweidrahtleitung völlig normal (elektrische Störungen gibt es immer). Wächst er schnell oder genauso schnell wie „Polls", stimmt etwas mit Abschlusswiderständen, Masse oder Baudrate nicht. Mehr dazu unter [Fehlersuche](Fehlersuche#modbus-rtu).
