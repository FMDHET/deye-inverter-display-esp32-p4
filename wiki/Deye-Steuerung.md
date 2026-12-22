# Deye-Steuerung — Akku laden und entladen

> [!CAUTION]
> Diese Seite beschreibt, wie man **in den Wechselrichter hineinschreibt**. Das ist etwas anderes, als ihn nur auszulesen: hier ändert man das Verhalten eines Geräts, das an der Hausinstallation und am öffentlichen Netz hängt.
>
> Die Registeradressen sind an einem konkreten **Deye SG04LP3** durch Ausprobieren gefunden worden — sie stehen in keinem offiziellen Handbuch. Bei einem anderen Modell oder einer anderen Gerätesoftware kann dieselbe Adresse etwas völlig anderes bedeuten. **Vorher immer mit dem [Register-Werkzeug](Web-Mirror#register-werkzeug-deye) nachsehen, was an der Adresse steht.**

## Die drei Betriebsarten

Tippst du auf dem Hauptbildschirm auf den Deye-Kreis, öffnet sich ein Fenster mit drei Knöpfen und einem Schieber für die Leistung:

| Knopf | Was passiert |
| --- | --- |
| **Normal** | Der Wechselrichter macht, was er für richtig hält — der übliche Betrieb. |
| **Laden** | Die Batterie wird zwangsweise geladen, auch aus dem Netz. |
| **Entladen** | Die Batterie wird zwangsweise entladen, notfalls ins Netz. |

Wichtig: es passiert erst etwas, wenn du **„Übernehmen"** drückst. Einen Knopf antippen wählt nur aus.

Wozu man das braucht? Zum Beispiel: Strom ist an der Börse gerade billig oder sogar negativ — dann lohnt es sich, den Akku aus dem Netz zu füllen. Oder umgekehrt: der Preis ist hoch, und man will den Akku verkaufen. Automatisieren lässt sich das über [Home Assistant](MQTT-und-Home-Assistant).

## Welche Register geschrieben werden

Geschrieben wird immer mit **FC16**, dem Befehl für „schreibe mehrere Register" — auch dann, wenn nur ein einzelnes Register geändert wird. Der Deye nimmt den einfacheren Befehl FC06 an diesen Adressen nicht an. Solche Eigenheiten sind bei Modbus-Geräten normal.

### Normal

Zurück in den Regelbetrieb. Alles wird auf Ausgangswerte gesetzt:

| Register | Wert | Bedeutung |
| --- | --- | --- |
| 142 | 2 | Betriebsart „Zero Export to CT" — auf null am Zähler regeln |
| 143 | 20000 | maximale Verkaufsleistung in Watt |
| 126 | 5000 | |
| 127 | 10 | |
| 128 | 40 | |
| 166–171 | 13 | Ziel-Ladezustand der sechs Zeitfenster, in Prozent |
| 172–177 | 0 | Laden aus dem Netz: für alle sechs Zeitfenster aus |

Die „sechs Zeitfenster" sind eine Deye-Eigenheit: man kann den Tag in sechs Abschnitte teilen und für jeden festlegen, bis zu welchem Ladezustand geladen werden soll und ob dafür Netzstrom erlaubt ist. Wir setzen alle sechs gleich, weil wir die Zeitsteuerung nicht benutzen — wir wollen ja *jetzt* etwas.

### Laden

Hier gibt es eine Überraschung, die viel Zeit gekostet hat:

| Register | Wert | Bedeutung |
| --- | --- | --- |
| 126 | Leistung in Watt | wird gesetzt, **aber vom Gerät ignoriert** |
| 127 | 99 | |
| 128 | Leistung ÷ 50 | **der Ladestrom in Ampere** — hierauf reagiert er wirklich |
| 166–171 | 99 | Ziel-Ladezustand auf 99 % |
| 172–177 | 1 | Laden aus dem Netz erlaubt |

Zwei Dinge, die man wissen muss:

**Der Wechselrichter will Ampere, nicht Watt.** Man schreibt eine Wattzahl in Register 126, und nichts passiert. Der Wert, auf den er reagiert, ist der Ladestrom in Ampere in Register 128. Umgerechnet wird mit `Ampere = Watt ÷ 50`, weil der Batteriestrang etwa 50 Volt hat. Das ist eine Näherung — bei einer anderen Batteriespannung stimmt der Faktor nicht, und man lädt mit der falschen Leistung.

**Der Ziel-Ladezustand muss hoch.** Steht in den Registern 166–171 noch 13 %, hört der Wechselrichter bei 13 % einfach auf zu laden — er hat sein Ziel ja erreicht. Deshalb werden sie auf 99 % gesetzt. Und weil aus dem Netz geladen werden soll, müssen zusätzlich die Freigaben in 172–177 auf 1 stehen.

### Entladen

Hier ist es angenehm einfach:

| Register | Wert | Bedeutung |
| --- | --- | --- |
| 142 | 3 | Betriebsart „Selling First" — verkaufen hat Vorrang |
| 143 | Leistung in Watt | maximale Verkaufsleistung |

### Die Reihenfolge der Schritte

Ein Moduswechsel ist eine Folge **bestätigter Schritte**. Jeder Block wird erst gelesen, dann werden nur die abweichenden Register geschrieben, dann wird zurückgelesen. Ein Schritt, dessen Vorgänger nicht bestätigt ist, wird nicht ausgeführt.

| Wechsel | Reihenfolge | Was ein Fehler hinterlässt |
| --- | --- | --- |
| zu Normal | 142 = 2, **erst danach** 143 = 20000, dann 166–177, dann 126–128 | Bestätigt 142 nicht, bleibt 143 unverändert. Die Verkaufsgrenze steigt nie, solange „Selling First" noch stehen kann. |
| zu Entladen | 166–177 und 126–128 auf Normal (beendet ein Laden), 143 = Leistung, **erst danach** 142 = 3 | Ohne bestätigte Grenze wird „Selling First" nicht eingeschaltet. |
| zu Laden | 142 = 2 (beendet ein Entladen), 143 = 20000, 126–128, dann 166–171 vor 172–177 | Bestätigt 142 nicht, wird kein Netzladen freigegeben. |

Weil nur abweichende Register geschrieben werden, kostet ein „Normal" auf einem Wechselrichter, der schon normal steht, vier Lesezugriffe und keinen Schreibzugriff. Das schont das EEPROM des Deye. Lehnt ein Modell das Lesen eines Blocks ab, wird Register für Register gelesen.

Ein Zwangsmodus, dessen Schrittfolge **nicht vollständig bestätigt** ist, wird zu Ende geführt und nicht halb stehen gelassen. Die Firmware versucht die ganze Folge erneut, zuerst alle zehn Sekunden, nach sechs Versuchen jede Minute, und liest dabei zuerst. Bis der Modus bestätigt ist, gibt es **keine reine Leistungsänderung**: Scheitert beim Wechsel von Entladen zu Laden das Register 142, schreibt eine neue Ladeleistung aus dem Plan nicht einfach die Ladewerte samt Netzladefreigabe, sondern wiederholt die ganze Folge ab 142.

Auch **geänderte Ladewerte** in einem laufenden, bestätigten Ladevorgang (Leistung, Ziel-SoC aus dem Plan) werden nachgeholt. Scheitert das Schreiben von zum Beispiel 3 kW bis 60 % über bestätigten 6 kW bis 90 %, kommt die Firmware im Zehn-Sekunden-Takt zurück, liest zuerst und schreibt nur die Register, die noch abweichen. Die Wiederholung gilt genau diesem Auftrag in genau dieser Version: Gibt inzwischen jemand einen neuen Auftrag oder ändert die Werte erneut, schreibt sie kein einziges Register mehr. Der Energiemanager ändert die Ladewerte zudem nur noch über die Auftragsnummer (`deye_ctrl_retune_charge_seq`). Eine Ladung, die jemand anderes inzwischen gestartet hat, bekommt so nie die Sollwerte ihres Vorgängers.

Jede Änderung der Sollwerte innerhalb eines Auftrags (Leistung, Ziel-SoC, Drosselung) bekommt eine eigene **Version** (`ctrl.rev`). Der Zustand `ctrl.state` bezieht sich immer auf die jetzt verlangten Werte: 1 wartet, 2 wird geschrieben, 3 bestätigt, 4 fehlgeschlagen. Ein angehobenes Ladeziel erscheint so nie neben der Bestätigung des alten.

> [!NOTE]
> Ohne eigenes Profil ist „Normal" das **feste Profil dieser Anlage** (13 % Ziel-SoC in allen sechs Zeitfenstern, 20 000 W Verkaufsgrenze, 40 A Ladestrom). Wer im Wechselrichter vorher andere Werte hatte, bekommt sie beim Beenden eines Zwangs nur mit einem **eigenen Normalprofil** zurück (nächster Abschnitt). Auf `/deye` zeigt der Knopf **„Was ändert ‚Normal'?"** vorher rein lesend, welche Einstellungen des Wechselrichters vom geltenden Profil abweichen und welches Profil gilt (`GET /api/deye/normal`). Geschrieben wird dabei nichts.

### Das eigene Normalprofil

Statt der festen Werte kann „Normal" die Werte zurückschreiben, die **dein** Wechselrichter vorher hatte, zum Beispiel 35 % im dritten Zeitfenster. Das Profil umfasst genau die 17 Register, die „Normal" ohnehin schreibt (142, 143, 126–128, 166–177), und keine anderen.

**So entsteht es.** Auf `/deye` unter der Vorschau: „Eigenes Profil aus dem Deye lesen". Die Firmware liest alle 17 Register und zeigt sie neben dem festen Profil. Gespeichert wird erst, wenn du die Werte geprüft und bestätigt hast. Werte frei eintragen kann man nicht. Die Bestätigung gilt nur für genau die angezeigte Lesung und zehn Minuten lang. Wird dazwischen neu gelesen, ein Auftrag gegeben oder das Steuerziel geändert, muss neu gelesen werden.

Gelesen wird nur, wenn nichts von der Firmware im Wechselrichter steht oder stehen könnte: kein Zwangsbetrieb, keine offene Rücknahme, kein angefordertes und noch unbestätigtes Normal, Steuerziel nicht verschoben, Einstellungsspeicher lesbar. Antwortet auch nur ein Register nicht, wird nichts übernommen.

**Zulässige Werte.** Liegt ein Wert außerhalb, wird das ganze Profil abgelehnt.

| Register | Bedeutung | zulässig |
| --- | --- | --- |
| 142 | Betriebsmodus | nur 2 (Zero Export to CT) |
| 143 | Verkaufsgrenze | 0 bis 20000 W |
| 126 | Ladeleistung | 0 bis 20000 W |
| 127 | Ladeparameter | 0 bis 100 |
| 128 | Ladestrom | 0 bis 400 A |
| 166–171 | Ziel-SoC der Zeitfenster | 5 bis 100 % |
| 172–177 | Netzladen der Zeitfenster | im Gerät 0 oder 1, **gespeichert wird immer 0** |

Ein Profil kann den Wechselrichter damit nie in einem Zwangszustand lassen: Der Betriebsmodus ist immer 2, und das Netzladen der Zeitfenster bleibt aus, auch wenn es im Gerät beim Lesen eingeschaltet war. Die Übersicht zeigt das in der betroffenen Zeile an. Beides wird beim Schreiben zusätzlich fest gesetzt, unabhängig vom gespeicherten Inhalt.

**Bindung an ein Gerät.** Das Profil gehört zum Steuerziel, von dem es gelesen wurde: RS485-Bus und Adresse, dazu die Seriennummer des Wechselrichters (Register 3–7), wenn er sie beim Lesen geliefert hat. Liefert er keine, gilt nur Bus und Adresse; die Oberfläche sagt das. Bei jedem „Normal" wird neu geprüft:

| Lage | „Normal" schreibt |
| --- | --- |
| Bus, Adresse und Seriennummer passen | das eigene Profil |
| anderer Bus oder andere Adresse eingestellt | das feste Profil |
| der Wechselrichter meldet eine andere Seriennummer | das feste Profil |
| Seriennummer gespeichert, aber gerade nicht lesbar (drei Versuche) | das feste Profil |
| Einstellungsspeicher im Wiederherstellungszustand | das feste Profil |
| gespeichertes Profil einer unbekannten Version oder mit unzulässigem Wert | das feste Profil |

Welches Profil gilt und warum, steht unter der Vorschau („Normalprofil: …"), zusammen mit dem Profil, das das letzte „Normal" seit dem Start geschrieben hat. Ein Wechsel steht auch im Protokoll der Entscheidungen. Reihenfolge der Schritte, Rücklesen, Wiederholungen und die offene Rücknahme nach einem Neustart arbeiten mit beiden Profilen gleich. Laden und Entladen schreiben unterwegs weiter ihre eigenen festen Werte; erst „Normal" stellt das eigene Profil wieder her.

**Löschen** geht jederzeit, auch während ein Zwangsbetrieb läuft. Es wirkt beim nächsten „Normal", das dann wieder das feste Profil schreibt.

**Sicherung.** Die Einstellungssicherung (`GET /config`) enthält das Profil nur zusammen mit seiner Bindung (`deye_nprof` mit Bus, Adresse, Seriennummer und den 17 Werten). Beim Zurückspielen wird es nur übernommen, wenn alle Werte zulässig sind und Bus und Adresse zu dem Steuerziel passen, das **nach dem Import** gilt. Enthält dieselbe Datei RS485-Einstellungen, legt der Import sie für den Neustart ab; maßgeblich ist dann das Steuerziel dieser Einstellungen (der Master mit der niedrigsten Nummer und seine Adresse), nicht das gerade laufende. So nimmt das Display von Wechselrichter A eine Sicherung für Wechselrichter B samt dessen Profil vollständig an: Bis zum Neustart regelt es weiter A und schreibt dort bei „Normal" das feste Profil, nach dem Neustart regelt es B und stellt das Profil von B wieder her (nach der üblichen Geräteprüfung mit Bus, Adresse und Seriennummer). Wurden die RS485-Einstellungen der Datei nicht übernommen (etwa weil ein Zwangsbetrieb läuft), bleibt das bisherige Ziel maßgeblich.

Es gibt genau ein eigenes Profil. Ein übernommenes Profil ersetzt das bisher gespeicherte. Ein **übersprungenes** Profil (anderes Steuerziel, unzulässiger Wert) und eine Sicherung ohne Profil ändern nichts: Ein bereits gespeichertes eigenes Profil bleibt unverändert gespeichert und gilt weiter für das Gerät, an das es gebunden ist. Gelöscht wird es nur mit „Eigenes Profil löschen". Der Rest der Datei wird in jedem Fall übernommen.

Die Antwort des Imports sagt in `deye_nprof_note` genau, was mit dem Profil geschah: welches Profil aus der Sicherung gespeichert wurde (Bus, Adresse, Seriennummer) und welches es ersetzt, oder warum es übersprungen wurde und welches Profil stattdessen gespeichert bleibt (oder dass keines gespeichert ist). Dazu das Steuerziel nach dem Import (mit dem Zusatz „nach dem Neustart", wenn erst der Neustart es bringt), ob das gespeicherte Profil dafür nach Geräteprüfung gilt oder Normal das feste Profil schreibt, und bei ausstehendem Neustart dasselbe für das bis dahin laufende Ziel. Ein Beispiel (in der Antwort eine Zeile):

```
Eigenes Deye-Normalprofil aus der Sicherung gespeichert fuer Bus 0 / Adresse 7, Seriennummer 23B7654321.
Steuerziel nach dem Neustart: Bus 0 / Adresse 7. Das gespeicherte Profil gilt dafuer nach Geraetepruefung
bei jedem Normal (Bus, Adresse und, falls gespeichert, Seriennummer). Bis zum Neustart gilt noch das
laufende Steuerziel: Bus 0 / Adresse 1; dafuer schreibt Normal das feste Profil.
```

Ist weder in der Datei noch auf dem Gerät ein eigenes Profil, fehlt `deye_nprof_note`.

**Schnittstelle.**

| Aufruf | Wirkung |
| --- | --- |
| `GET /api/deye/normal?status=1` | welches Profil gilt, Bindung, Werte, Grund (ohne Buszugriff) |
| `GET /api/deye/normal` | Vorschau wie bisher, dazu `why`, `why_txt` und `profile` |
| `POST /api/deye/normal?do=read` | liest die 17 Register, liefert Werte, Urteil je Register und `token`; speichert nichts |
| `POST /api/deye/normal?do=save&token=N` | speichert genau die Lesung mit diesem `token` |
| `POST /api/deye/normal?do=delete` | löscht das eigene Profil |

> [!NOTE]
> **Zurück auf eine ältere Firmware:** Das Profil liegt in einem eigenen NVS-Eintrag (`dnprof`, 48 Byte, erstes Byte = Version). Ältere Builds kennen ihn nicht, lassen ihn unberührt und schreiben bei „Normal" das feste Profil. Nach der Rückkehr auf eine neuere Firmware ist das eigene Profil wieder da. Eine ältere Firmware übergeht beim Zurückspielen einer Sicherung den Eintrag `deye_nprof`.

### Wer hat den Auftrag gegeben?

Jeder Auftrag trägt seine **Quelle** (Display, MQTT, Web, Preisschwelle, Ladeplan, Leistungsdurchlauf, Zeitablauf) und eine **laufende Nummer**. Wer eine Sitzung gestartet hat, beendet sie über diese Nummer. Ein abgelaufener Auftrag kann so nur sich selbst beenden, auch wenn inzwischen jemand anderes dieselbe Betriebsart mit derselben Leistung gesetzt hat. `/api/deye/live` liefert unter `ctrl` dazu `src`, `src_name`, `seq`, `confirmed`, `pending`, `confirmed_w` und `fail_reg`.

Am Display steht die Quelle in der Hinweiszeile („Deye · Display · Laden bis 18:30 Uhr"). Ein Tipp auf den Akku zeigt, was angefordert, was zurückgelesen und was gemessen wurde. Auf `/deye` steht dasselbe im Reiter Energie unter „Status", zusammen mit den letzten Entscheidungen (`GET /api/em/who`).

### Zu welchem Gerät gehört der Eingriff?

Ein Zwangsmodus braucht ein **eindeutiges Ziel**. Ist unter RS485 kein Master eingerichtet, wird Laden oder Entladen sofort abgelehnt und nichts gespeichert. Im Protokoll steht „abgelehnt – kein Steuerbus (RS485-Master) eingerichtet", das Display lässt das Fenster offen und nennt den Grund. Früher wurde ein solcher Auftrag angenommen und konnte später an einem inzwischen eingerichteten Wechselrichter starten. „Normal" bleibt auch ohne Bus möglich. Ziel auswählen und gegen Änderungen sperren geschieht in einem Schritt, sodass eine gleichzeitige Änderung der RS485-Einstellungen entweder vorher vollständig gilt oder abgelehnt wird.

Mit dem Zwangsmodus merkt sich die Firmware auch, **an welchen Bus und welche Adresse** er geschrieben wurde. Solange ein Zwang aktiv oder eine Rücknahme offen ist, lehnen die RS485-Einstellungen (auch der Import einer Sicherung) jede Änderung ab, die das Steuerziel verschiebt: ein anderer Steuerbus, eine andere Adresse, ein zusätzlicher Master mit niedrigerer Nummer. Änderungen, die das Ziel nicht berühren, bleiben möglich.

Passt das Steuerziel nach einem Neustart trotzdem nicht mehr zum gespeicherten Eingriff, sendet die Firmware **nichts von selbst** an das neue Gerät. „Normal" an Wechselrichter B nimmt den Zwang an A nicht zurück. Die Hinweiszeile zeigt dann „Rücknahme am früheren Gerät offen". Es gibt zwei Auswege: die Einstellung zurückstellen, dann läuft die Rücknahme von selbst an, oder „Normal" von Hand geben (Display, Web, MQTT), dann geht Normal an das jetzt eingestellte Gerät. Ein neuer Zwangsmodus wird bis dahin abgelehnt.

### Tut der Akku, was bestätigt wurde?

Bestätigte Register heißen noch nicht, dass der Akku auch so arbeitet. Die Firmware vergleicht deshalb die gemessene Akkuleistung mit dem Auftrag. Läuft der Akku nach einer Minute Einschwingzeit 45 Sekunden lang in die **falsche Richtung** (Toleranz 150 W), steht das in der Auftragsanzeige („seit 45 s entlädt der Deye mit 1,2 kW") und Home Assistant bekommt den Sensor „Deye-Akku gegen den Auftrag" (`alert_dir`), einmal zu Beginn und einmal zur Entwarnung. Ohne frischen Messwert heißt es „Wirkung unbekannt". Weniger Ladeleistung kurz vor dem Ziel ist kein Alarm.

## Leistungsgrenzen

| | |
| --- | --- |
| Minimum | 1000 W |
| Maximum beim Schreiben | 20000 W |
| Maximum am Schieber | 22000 W (wird auf 20000 begrenzt) |

## Warum das Schreiben in einem eigenen Programmteil läuft

Ein Schreibvorgang auf der Zweidrahtleitung dauert. Die Anfrage muss gesendet werden, das Gerät muss antworten, und wenn gerade eine Abfrage läuft, muss man warten, bis der Bus frei ist. Das können mehrere hundert Millisekunden sein.

Würde man das direkt aus dem Bildschirm-Programmteil machen, wäre die Anzeige in dieser Zeit **eingefroren** — der Touchscreen würde nicht reagieren. Deshalb gibt es eine eigene Task (`deye_ctrl`), die auf dem zweiten Rechenkern läuft und nichts anderes tut, als auf Aufträge zu warten und sie abzuarbeiten.

Nebeneffekt: es entsteht **keine Warteschlange**. Wenn du den Schieber bewegst und dreimal „Übernehmen" drückst, gilt immer nur der letzte Auftrag. Das ist genau richtig — man will nicht, dass drei alte Sollwerte hintereinander abgearbeitet werden.

> [!IMPORTANT]
> Diese Task darf erst gestartet werden, **nachdem** die Zweidrahtleitung läuft — sie braucht deren Zugriffssperre. War die Reihenfolge falsch, stürzte das Gerät beim Start ab.

## Ein Zwang ist nur geborgt

Ein erzwungener Modus lebt **im Wechselrichter**, nicht im Display. Das Display schickt einmal ein paar Register und hat danach keine Macht mehr darüber. Daraus folgen drei Dinge, die absichtlich so eingebaut sind:

**Ein Neustart hebt den Zwang auf.** Früher lebte der Modus nur im Arbeitsspeicher: nach einem Update stand auf dem Bildschirm „Normal", während der Deye unbeeindruckt weiter mit 5 kW aus dem Netz lud. Der Modus wird deshalb im NVS mitgeschrieben — aber beim Start nicht *wiederhergestellt*, sondern **abgeräumt**: findet die Firmware beim Hochlaufen einen gespeicherten Zwangsmodus, schreibt sie ungefähr zehn Sekunden später aktiv „Normal" in den Wechselrichter und protokolliert das (`stored mode '…' survived the restart … undoing it`). Die zehn Sekunden sind Absicht — so lange braucht die Zweidrahtleitung, bis sie sauber läuft.

Der gespeicherte Modus wird dabei erst **gelöscht, wenn der Wechselrichter „Normal" bestätigt hat** — und zwar alle 17 Register, nicht nur 142 und 143. Das gilt für jeden Weg zu Normal: den Taster am Display, MQTT, das Ende einer Sitzung, den Zeitablauf und den Neustart. Auch ein Druck auf „Normal" löscht den Merker nicht sofort. Fällt zwischen dem Druck und dem ersten Schreiben der Strom aus, räumt der nächste Start trotzdem ab.

Solange die Bestätigung fehlt, ist die **Rücknahme ausstehend**. Das steht in der Hinweiszeile am Display, auf `/deye` und in `ctrl.owed`. Die Firmware versucht es von selbst weiter: sechs Mal im Abstand von zehn Sekunden, danach jede Minute, ohne Ende. Ein Wiederholungsversuch **liest zuerst** und schreibt nur die fehlenden Register. Ein toter Bus kostet so eine Wartezeit, aber keine Schreibzyklen. Kommt der Bus zurück, wird nachgeholt, was fehlt. Home Assistant bekommt dafür den Sensor „Rücknahme offen".

Ein Zwangsmodus, dessen Merker sich nicht speichern lässt, wird **abgelehnt**. Ohne Merker könnte ihn nach einem Neustart niemand zurücknehmen.

Damit ist die Regel einfach: **nach einem Stromausfall, einem Absturz oder einem Update ist der Akku wieder im Normalbetrieb.** Ein Zwang, den niemand mehr beaufsichtigt, ist genau das, was man nach einem unerwarteten Neustart nicht will.

**Ein Zwang läuft nach zwei Stunden ab.** Danach fällt die Firmware selbst auf Normal zurück (`DEYE_FORCE_MAX_S`). Auf `/deye` steht unter `ctrl.left` die restliche Zeit in Sekunden.

**„Normal“ gehört zu einem Gerät.** Ein „Normal“, das einen Zwang zurücknimmt, wird nur an den Wechselrichter geschrieben, in den der Zwang geschrieben wurde. Ein „Normal“ ohne laufenden Zwang gehört zu dem Steuerziel (RS485-Master, Adresse), das beim Tippen eingestellt war. Ohne Steuerbus beendet es nur die Anforderung im Display: es wird **nichts geschrieben**, und der Zustand des Wechselrichters gilt als **ungeprüft** (`ctrl.state` = 5 in `/api/deye/live`, mit Grund unter „Wer regelt gerade?“). Auch eine Wiederholung schreibt nie an ein Gerät, das erst später eingerichtet oder umgestellt wurde. Steht das Steuerziel wieder auf dem richtigen Gerät, wird nachgeholt. Ein neues „Normal“ von Hand (Display, Web, MQTT) gilt für das dann eingestellte Gerät. Das Ende einer Sitzung („Normal“ einer abgelaufenen oder gestoppten Sitzung, auch das gespeicherte MQTT-„Normal“ der klassischen Auswahl) ist kein solcher Handgriff: es schickt eine offene Rücknahme nie an ein anderes Gerät.

**Kein Auftrag ohne Aufgabe, die ihn ausführt.** Ein neuer Zwangsauftrag wird nur angenommen, wenn die Schreibaufgabe läuft und in den letzten zwei Minuten eine Runde gedreht hat. Ein zeitgesteuerter Auftrag aus dem Web oder über MQTT braucht zusätzlich den Energiemanager, der die Sitzung überwacht (letzte Runde höchstens 60 s alt). Sonst lautet die Ablehnung „die Deye-Steuerung (Schreibaufgabe) läuft nicht“ bzw. „die Überwachung (Energiemanager) läuft nicht“. „Normal“ und „Stopp“ gehen immer.

**Die Untergrenze beim Entladen hält auch ohne Energiemanager.** Der Wechselrichter kennt kein Register für eine Entlade-Untergrenze. Der Auftrag trägt sie deshalb mit sich. Die Schreibaufgabe beendet das Entladen selbst und protokolliert es, sobald der gemessene Ladestand die Grenze erreicht oder seit 120 s kein gültiger, frischer Ladestand mehr kam. Angenommen wird ein solcher Auftrag nur mit einem frischen, gültigen Ladestand über der Grenze — gelesen erst, nachdem das Zielgerät festgelegt und gesperrt ist.

**Jede Ablehnung hat ihren eigenen Grund.** „kein Steuerbus“, „kein aktueller Ladestand“, „Ladestand schon an der Untergrenze“, „Uhrzeit noch nicht gestellt“, „Rücknahme am früher eingestellten Gerät steht noch aus“ hatten teils denselben Fehlercode, und die erste Abfrage gewann — ein Ladeversuch ohne Bus meldete einen fehlenden Ladestand. Display, Web und MQTT nehmen ihren Text jetzt aus derselben Tabelle.

**Die Schreibbefehle werden nachgelesen.** Alle Register eines Modus werden nach dem Schreiben blockweise zurückgelesen und verglichen, auch die zwölf Zeitfenster-Register (166–177). Früher zählten nur 142/143 und 127/128. Ein einzelnes nicht ausgeschaltetes Netzladen-Fenster konnte so hinter einem bestätigten Modus verschwinden. Vorher wurden alle Rückgabewerte verworfen — ein Modus, dessen Schreibvorgänge stillschweigend scheiterten, sah auf dem Bildschirm genauso aus wie einer, der funktionierte. Im Log steht jetzt `reg143 = 5000 verified` oder eben `inverter reports 20000 -- NOT applied`, und `/api/deye/live` liefert unter `ctrl` mit, wie viele Register geprüft wurden und wie viele davon nicht stimmten.

## Der SLS-Schutz

### Das Problem

Bei Zwangsentladung kann eine Menge Leistung ins Netz gehen: der Akku entlädt, die Sonne scheint zusätzlich, und alles fließt nach draußen. Dein Hausanschluss ist aber für einen bestimmten Strom ausgelegt — begrenzt durch den Hauptschalter, meistens 35 Ampere.

Überlastung in Einspeiserichtung ist genauso ein Problem wie in Bezugsrichtung. Nur merkt man es weniger, weil nichts spürbar ausfällt.

### Die Lösung

Im Menü „System" stellst du ein, wie viel Ampere dein Hauptschalter hat. Daraus rechnet die Firmware eine Grenze:

```text
maximaler Export  =  Ampere  ×  3 Phasen  ×  230 Volt  ×  0,9
```

Der Faktor 0,9 ist ein Sicherheitsabstand: es wird bei 90 Prozent der theoretischen Grenze eingegriffen, nicht erst bei 100.

Gerechnet wird dabei mit dem **Regelwert** des Netzzählers, samt seiner 12-Sekunden-Frischegrenze — nicht mit der Zahl, die auf dem Bildschirm steht. Die kann ein Ersatzwert sein und hat keine eigene Altersgrenze; ein Schutz, der auf einen toten Messwert hin eingreift (oder gerade nicht eingreift), ist keiner. Ist der Netzwert nicht frisch, greift der Schutz nicht ein — und die Zähler-Emulation hört in dieser Lage ohnehin auf zu antworten, sodass der Deye auf seinen eigenen Wandler zurückfällt.

| Hauptschalter | Grenze |
| --- | --- |
| 16 A | 9,9 kW |
| 20 A | 12,4 kW |
| 25 A | 15,5 kW |
| 35 A | 21,7 kW |
| 50 A | 31,0 kW |
| 63 A | 39,1 kW |

Wird die Grenze überschritten, drosselt die Firmware Register 143 (die Verkaufsleistung), bis die Einspeisung wieder passt.

Der wichtige Teil: **dein eingestellter Wunschwert bleibt unangetastet.** Es gibt zwei getrennte Zahlen — was du wolltest und was gerade tatsächlich geschrieben ist. Sinkt die Einspeisung wieder (weil zum Beispiel eine Wolke kommt oder die Waschmaschine anläuft), wird dein Wunschwert automatisch wiederhergestellt.

**Angefordert ist nicht übernommen.** Der Schutz unterscheidet drei Dinge: die angeforderte Leistung, die vom Wechselrichter zurückgelesene Leistung und den Zeitpunkt der Zählermessung.

* Solange ein Drosselschritt **nicht zurückgelesen** ist, wird derselbe Überschuss nicht ein zweites Mal abgezogen. Aus 8 kW und 2 kW Überschuss werden 6 kW und nicht, beim nächsten gleichen Messwert, 4 kW. Wächst der Überschuss in dieser Zeit über das hinaus, was der offene Schritt abdeckt, wird sofort nachgezogen, gerechnet von der zuletzt bestätigten Leistung.
* Nach der Bestätigung zählt erst ein Messwert, der **nach** ihr aufgenommen wurde. Ein älterer zeigt noch die Einspeisung vor dem Schritt.
* Bleibt die Bestätigung **15 Sekunden** aus, wartet der Schutz nicht länger und reduziert wieder von der angeforderten Leistung aus, wie früher. Das ist für eine Sicherung die vorsichtigere der beiden Möglichkeiten: Sie verlangt nie mehr Leistung als die Rechnung vom bestätigten Wert, und „nicht bestätigt" kann auch heißen, dass der Schritt angekommen ist und nur das Rücklesen scheiterte. Zu viel gedrosselt kostet etwas Einspeisung, bis die langsame Rückgabe greift.
* Auf einen unbestätigten Schritt wird auch keine Leistung zurückgegeben.
* Eine Korrektur gilt nur für den Auftrag, für den sie berechnet wurde. Der Schutz liest Auftragsnummer, Version der Sollwerte, angeforderte und bestätigte Leistung und den Benutzerwunsch in einem Schritt. Hat inzwischen jemand einen neuen Auftrag gegeben (auch dieselbe Betriebsart mit derselben Leistung) oder die Leistung geändert, wird die Korrektur verworfen. Beim Übernehmen wird sie außerdem auf den Benutzerwunsch dieses Moments begrenzt. Aus 10 kW gerechnete 8 kW landen so nie in einer inzwischen gestarteten 2-kW-Entladung.

Im Protokoll sieht man beides:

```text
W modbus_tcp: SLS guard: export 22400 W > limit 21735 W (SLS 35A) -- throttle → 18000 W
I modbus_tcp: SLS guard: export 19100 W OK -- restore → 20000 W
```

> [!WARNING]
> Das ist **Software**. Sie greift nur, wenn ein Messwert vorliegt, und sie hat womöglich Fehler. Sie ist eine Bequemlichkeit und ausdrücklich **kein Ersatz** für die Schutzeinrichtungen der Anlage. Die richtige Absicherung deines Hausanschlusses ist Sache der Elektroinstallation.

## Was der Wechselrichter selbst misst

Der RTU-Master liest neben Ladezustand und Akkuleistung, die das Energiemodell braucht, im selben 2-Sekunden-Takt vier weitere Registerblöcke und legt sie fertig skaliert ab. Der Tab „Zähler & Deye" auf `http://<ip-des-geräts>/deye` zeigt sie unter **„Was der Deye daraus macht"**: oben drei Kacheln — **WR-Ausgang**, **Batterie** und **[Wirkungsgrad](#wirkungsgrad)** —, darunter der Vergleich mit dem gesendeten Zählerwert und die Werte je Phase. `GET /api/deye/live` liefert dasselbe als JSON.

| Block | Register | Inhalt |
| --- | --- | --- |
| Batterie | 586…592 | Temperatur, Spannung, Ladezustand, Leistung, Strom |
| Netz | 598…625 | Spannung je Phase, interne Messung, **externer Wandlereingang (CT)**, Bilanz, Frequenz |
| Ausgang | 627…655 | Wechselrichterausgang und Last je Phase, Backup-/UPS-Ausgang |
| PV | 672…683 | Leistung, Spannung und Strom der vier MPPT-Eingänge |

Zusammen rund 76 Register, etwa 230 ms des 2-Sekunden-Takts. Zwischen den Blöcken prüft der Bustask, ob eine Register-Probe, die [Modbus-Bridge](Modbus-Bridge) oder der Selbsttest wartet, und bricht dann ab — deren Antwortzeit bleibt unverändert. Antwortet ein Block fünfmal hintereinander nicht, wird er nur noch alle 30 Sekunden gefragt: an einem Modell mit anderer Registerkarte würde er sonst dauerhaft drei Lesezeitüberschreitungen pro Runde auf dem Bus verbrennen, der den Regelpfad trägt.

**Der interessante Wert ist der CT-Eingang.** Das ist derjenige, den die [Eastron-Emulation](Modbus-RTU) füttert und auf den der Wechselrichter regelt. Die Seite stellt ihn direkt neben den gesendeten Wert:

```text
An den Deye gesendet: 17 W  →  vom Deye am CT gemessen: 3 W   (Differenz -14 W)
```

Damit lässt sich in einem Blick prüfen, ob eine Phasenmanipulation überhaupt ankommt. Weicht dauerhaft etwas anderes an als gesendet, stimmen Vorzeichen oder Phasenzuordnung nicht.

### Vorzeichen

Überall gilt: **positiv heißt, die Leistung fließt in den Wechselrichter hinein.**

| | positiv | negativ |
| --- | --- | --- |
| Batterie | entlädt (aus dem Akku in den Wechselrichter) | lädt |
| AC-Ausgang | zieht AC-seitig (lädt den Akku) | speist ein (Haus/Netz) |
| Netz (CT, intern, gesamt) | Netzbezug | Einspeisung |

> [!NOTE]
> Der Wechselrichter meldet seine Ausgangsleistung (Register 633…636) **entgegengesetzt** zu seinem eigenen Akkuregister: beim Laden stehen dort −2803 W, obwohl er AC-seitig zieht. Die Firmware dreht das Vorzeichen einmal beim Auslesen, damit für alle Werte dieselbe Regel gilt. Die Last- und UPS-Register (640…655) bleiben roh — hängt nichts am Backup-Port, spiegeln sie den AC-Fluss und liegen dadurch gegenläufig zum Ausgang.

## Wirkungsgrad

Wie viel von dem, was aus dem Akku kommt, kommt am AC-Ausgang wirklich an? Und wie viel vom Netzstrom landet beim Laden tatsächlich im Akku? Das zeigt die Kachel **Wirkungsgrad** im Tab „Zähler & Deye".

| Zeile | Bedeutung |
| --- | --- |
| große Zahl | der aktuelle Wert, darunter die Richtung: `Batt→AC` beim Entladen, `Batt+PV→AC` wenn die Sonne mitspeist, `AC→Batt` beim Laden |
| Entladen Ø | Energie aus dem Akku (plus PV) → Energie am AC-Ausgang, in kWh, und wie lange schon gezählt wird |
| Laden Ø | Energie AC-seitig hinein → Energie im Akku |
| Langzeit Ø | beide Richtungen über die ganze Betriebszeit; am Rechner zusätzlich die kWh und das Startdatum |

Gerechnet wird mit dem, was der Deye selbst misst — Akkuleistung (Register 590), PV-Leistung (672…675) und AC-Ausgang (636):

```text
Entladen:  Wirkungsgrad = AC-Ausgang / (Akku + PV)
Laden:     Wirkungsgrad = (Akku − PV) / AC-Eingang        (jeweils als Betrag)
```

**Warum PV mitzählt:** scheint die Sonne, speisen Akku und Module den Wechselrichter gemeinsam. Nur die Summe steht seinem AC-Ausgang gegenüber. Nachts ist es reiner Akku. Läuft der Akku, während der Wechselrichter nichts abgibt (er versorgt nur sich selbst), zählt das als Verlust beim Entladen — genau das ist die Frage „was kommt aus dem Akku, und was davon kommt an". Laden nur aus PV (Gleichstrom zu Gleichstrom) ist keine Umwandlung durch den Wechselrichter und wird nicht gezählt.

**Gezählt wird nur bei ruhiger Leistung.** Ändert sich die Leistung, hinkt das Akkuregister dem AC-Register mehrere Sekunden hinterher. Gesehen wurden −8229 W am Akku neben 841 W am AC-Ausgang, drei Runden lang — rechnerisch 978 %. Eine Runde zählt deshalb nur, wenn

* beide Seiten höchstens 150 W (oder 5 %) von der vorigen Runde abweichen, **und**
* nicht mehr herauskommt als hineingeht (plus 2 % Messtoleranz).

Die erste Bedingung allein ließe ein eingefrorenes, unstimmiges Wertepaar durch; die zweite allein würde nur die zu hohen Werte wegschneiden und den Schnitt nach unten ziehen. Unter 50 W steht in der Kachel `–`: dort ist der Wert nur Rauschen.

**Wann was zurückgesetzt wird:**

| Ereignis | Entladen Ø | Laden Ø | Langzeit |
| --- | --- | --- | --- |
| Knopf „Wirkungsgrad zurücksetzen" oder `POST /api/deye/eff/reset` | ja | ja | nein |
| Akku 60 Minuten ununterbrochen auf 100 % | ja, einmal pro Vollphase; dahinter steht dann „seit voll" | nein | nein |
| Neustart oder Update | ja | ja | nein |

Der Rücksetzer bei vollem Akku sorgt dafür, dass „Entladen Ø" immer die Entladung seit der letzten Vollladung beschreibt. Fällt der Ladezustand zwischendurch unter 100 %, beginnt die Stunde von vorn.

**Der Langzeitwert** liegt im NVS (Namensraum `modbus`, Schlüssel `deye_eff`). Er wird höchstens alle 15 Minuten geschrieben und zusätzlich bei jedem geordneten Neustart — auch vor einem Update. Ein Stromausfall kostet also höchstens die letzten 15 Minuten. Einen Weg zum Zurücksetzen gibt es absichtlich nicht.

Gemessen an diesem Gerät: rund **94,5 % beim Laden** mit 17 kW, **93–94 % beim Entladen** mit 2 kW.

In `GET /api/deye/live` steht das alles unter `eff`:

| Feld | Bedeutung |
| --- | --- |
| `ok` | `1`, wenn die letzte Runde gezählt wurde — nur dann ist ein Momentanwert sinnvoll |
| `dis_dc`, `dis_ac` | Entladen: Wh hinein (Akku + PV) und Wh am AC-Ausgang |
| `chg_ac`, `chg_dc` | Laden: Wh AC-seitig hinein und Wh im Akku |
| `dis_since`, `since` | Sekunden, seit Entladen bzw. Laden gezählt wird |
| `dis_full` | `1`, wenn die Entlade-Statistik zuletzt durch einen vollen Akku neu begonnen hat |
| `full` | Sekunden, die der Akku gerade ununterbrochen auf 100 % steht (`0` = nicht voll) |
| `lt` | Langzeitwerte: `dis_dc`, `dis_ac`, `chg_ac`, `chg_dc` in Wh, `start` als Unix-Zeit (`0`, solange die Uhr beim ersten Zählen noch nicht stand) |

## Wirkungsgrad nach Leistung

Ein Durchschnitt sagt nicht, **bei welcher Leistung** der Deye am wirtschaftlichsten arbeitet. Beim Entladen mit wenigen hundert Watt frisst sein fester Eigenverbrauch einen großen Teil, bei sehr hoher Leistung wachsen die Leitungsverluste mit dem Quadrat des Stroms (17 kW bei 52 V sind über 300 A). Dazwischen liegt ein Bereich, in dem er am besten ist. Die Karte **„Wirkungsgrad nach Leistung"** im Tab „Zähler & Deye" zeigt ihn.

**Wie gezählt wird.** Jede Pollrunde, die auch in den Wirkungsgrad oben eingeht (ruhig und plausibel, siehe [oben](#wirkungsgrad)), wird zusätzlich nach ihrer **AC-Leistung** einer von 29 Stufen zugeordnet — beim Entladen nach der abgegebenen, beim Laden nach der aufgenommenen Leistung. So teilen sich beide Kurven eine Achse.

```text
50 · 150 · 300 · 500 · 750 W · 1 bis 5 kW in 250-W-Schritten · 5 · 6 · 7 · 8 · 10 · 12 · 15 · 20 kW und darüber
```

Unten sind die Stufen fein, weil die Kurve dort steil ist, und zwischen 1 und 5 kW, wo das Haus meistens läuft, 250 W breit. Runden mit weniger als 50 W auf der AC-Seite gehen beim Entladen in den **Leerlauf**: Der Akku versorgt dann nur den Wechselrichter selbst. Daraus ergibt sich der Eigenverbrauch in Watt.

Die Karte und die zum [Leistungsdurchlauf](#leistungsdurchlauf) sind beim Öffnen der Seite **eingeklappt**. Zugeklappt nennt die Kopfzeile die Bestwerte bzw. den Stand eines laufenden Durchlaufs, ein Klick auf die Überschrift klappt auf.

> [!TIP]
> Alle Abschnitte im Tab „Zähler & Deye" lassen sich umsortieren: am Griff oben rechts ziehen (Maus oder Finger) oder den Griff anwählen und die Pfeiltasten benutzen. Die Reihenfolge merkt sich der Browser, also getrennt für Telefon und Rechner. Am Ende des Tabs:
>
> * **Als Standard speichern** legt die aktuelle Reihenfolge auf dem Gerät ab (NVS `disp`/`sec_order`, auch in der Einstellungssicherung). Sie gilt für jeden Browser, der nicht selbst sortiert hat — ein neues Telefon bekommt sie also gleich.
> * **Standardreihenfolge** verwirft die eigene Reihenfolge dieses Browsers und folgt wieder dem Standard des Geräts.
> * **Werksreihenfolge** stellt die eingebaute Reihenfolge her (als eigene Reihenfolge dieses Browsers; der Standard auf dem Gerät bleibt).
>
> `GET /api/ui/order` liefert den Standard als `{"order":"live,curve,…"}`, `POST /api/ui/order?o=…` setzt ihn, `o=` leer löscht ihn.

**Was die Karte zeigt:**

| Teil | Bedeutung |
| --- | --- |
| Ergebnissatz oben | je Richtung die Leistung mit dem besten Wirkungsgrad, der Bereich bis 0,5 Prozentpunkte darunter und — nach einem Durchlauf — der gegengeprüfte Wert; dazu der Eigenverbrauch im Leerlauf |
| Diagramm | Wirkungsgrad über der AC-Leistung (logarithmische Achse 0,05…22 kW). Gefüllte Punkte: Stufen der Dauerstatistik, ab 10 s Messzeit, blass unter 5 Minuten. Ringe: Stufen aus dem letzten [Durchlauf](#leistungsdurchlauf). Gestrichelt: das Verlustmodell |
| Tabelle (Rechner, aufklappbar) | je Stufe Wirkungsgrad und Messzeit beider Richtungen, dazu der Leerlauf |

**Das Verlustmodell.** An die Stufen wird `Verlust(P) = a + b·P + c·P²` angepasst: `a` ist der feste Eigenverbrauch, `b` der zur Leistung proportionale Anteil, `c` die Leitungsverluste (I²R). Gewichtet wird mit der Messzeit, höchstens eine Stunde je Stufe; schon eine einzelne Durchlaufstufe (rund 20 s Messzeit) geht ein. Gebraucht werden mindestens drei Stufen über einen Faktor 3 Leistung. Wird `a` oder `c` negativ, was physikalisch nicht sein kann, rechnet die Seite ohne diesen Term neu. Das Maximum liegt bei `P = √(a / c)`. Liegt es außerhalb des gemessenen Bereichs, sagt der Ergebnissatz das so.

> [!NOTE]
> Unter etwa 500 W machen schon 20 W Messfehler des Deye mehrere Prozentpunkte aus. Dort ist die Kurve eine Tendenz. Belastbarer wird sie mit der [Gegenprobe](#gegenprobe-mit-dem-netzzähler) des Durchlaufs.

**Gespeichert** wird die Kurve im NVS (Namensraum `modbus`, Schlüssel `deye_effc`, rund 0,7 KB), so oft und so sicher wie der Langzeitwert: höchstens alle 15 Minuten, bei jedem geordneten Neustart und nur, wenn sich etwas geändert hat. Weil dieselbe 24-KB-Partition alle Zugangsdaten hält, **verzichtet die Kurve aufs Speichern**, sobald weniger als 128 Einträge (4 KB) frei sind. Statistik darf nie eine Einstellung verdrängen. Der Knopf „Kurve zurücksetzen" setzt alle Stufen auf null, solange kein Durchlauf läuft.

## Leistungsdurchlauf

Im Alltag fährt der Deye nur die paar Leistungen, die das Haus gerade braucht. Bis jede Stufe der Kurve gefüllt ist, vergehen Wochen. Der **Leistungsdurchlauf** in der Karte darunter erledigt das in einer Viertelstunde. Er schaltet den Akku nacheinander auf feste Leistungen, zuerst Entladen, dann Laden oder umgekehrt, je Stufe 30 Sekunden:

| Einstellung | Vorgabe | Bereich |
| --- | --- | --- |
| Richtung | Entladen und Laden | eine oder beide |
| von / bis / Schritt | 500 W bis 5 kW in 500-W-Schritten, also 10 Stufen | bis 20 Stufen, je 250…20000 W; das obere Ende kommt immer dazu |
| je Stufe | 30 s | 30 s…30 min |
| davon Einschwingen | 10 s, nicht gemessen | ab 10 s, mindestens 20 s kürzer als die Stufe |
| SoC min / max | 20 % / 95 % | Entladen endet bei SoC min, Laden bei SoC max |

Mit den Vorgaben dauert ein Durchlauf in beide Richtungen etwa 11 Minuten: 2 × 10 Stufen à 30 s plus 60 s Pause. 30 Sekunden reichen für einen elektrischen Messpunkt. Der Wechselrichter nimmt die neue Leistung in wenigen Sekunden an, das Batterieregister hinkt etwa drei Runden hinterher, und die Ruheprüfung verwirft genau diese Runden. Thermisch eingeschwungen ist das Gerät nach 30 s nicht. Wer den Einfluss der Erwärmung sehen will, stellt längere Stufen ein.

Bei beiden Richtungen beginnt der Durchlauf mit der Richtung, die mehr Platz hat (ab 50 % SoC mit Entladen). Gemessen werden nur Runden, die auch die Kurve zählt. Die fließen also ohnehin in sie ein. Zusätzlich hält der Durchlauf je Stufe eigene Mittelwerte fest und zeigt sie in einer Tabelle.

**Sicherheit**, in dieser Reihenfolge:

* **Der Nutzer hat Vorrang.** Ändert jemand am Display, per MQTT oder durch die 2-Stunden-Grenze die Betriebsart oder die Leistung, endet der Durchlauf sofort und **lässt den Wechselrichter in Ruhe**, statt die neue Wahl mit Normal zu überschreiben.
* Starten lässt er sich nur aus dem Normalbetrieb.
* Der Durchlauf darf bis 250 W hinunter. Schieberegler, MQTT und Home Assistant bleiben bei 1000 W bis 20 kW (`deye_ctrl_apply_sweep` gegenüber `deye_ctrl_apply`), damit ein „Normal mit 0 W" vom Display keinen 250-W-Sollwert für den nächsten Zwangsmodus hinterlässt.
* Die SoC-Grenzen beenden eine Richtung vorzeitig, auch mitten im Einschwingen.
* Antwortet der Deye 30 Sekunden nicht, endet der Durchlauf mit Normal.
* Gemessen wird erst, wenn der Wechselrichter die Leistung der Stufe **bestätigt** hat: derselbe Auftrag, die jetzt verlangten Werte, die zurückgelesene Leistung. Ist die Bestätigung nach der Einschwingzeit noch unterwegs (langsamer Bus, Drosselung), wartet der Durchlauf bis zu 30 Sekunden länger und misst dann die volle Zeit. Lehnt der Wechselrichter die Leistung ab oder bleibt die Bestätigung aus, endet der Durchlauf mit Normal. Eine Stufe mit der falschen Leistung wäre schlimmer als keine. Auch während des Messens zählen nur Runden mit bestätigter Leistung in der Richtung der Stufe.
* Nimmt die Akku-Steuerung eine Stufe gar nicht erst an (kein Steuerbus, Merker nicht speicherbar), endet der Durchlauf mit „Deye hat den Auftrag abgelehnt". Der Grund steht im Protokoll.
* Zwischen den Richtungen schaltet er für 60 Sekunden auf **Normal**: Der Lade-Registersatz schreibt die Betriebsart (Register 142) nicht, und direkt von „Selling First" auf Zwangsladen bliebe 142 stehen.
* Eine Richtung darf höchstens 110 Minuten dauern. Eine Leistungsänderung im laufenden Modus startet die 2-Stunden-Uhr der Zwangsmodi **nicht** neu (`deye_ctrl_retune`), damit sich ein Zwangsmodus nicht beliebig verlängern lässt.
* Der SLS-Schutz drosselt eine Entladestufe wie sonst auch. Die Stufe misst dann die Leistung, die sie bekommen hat, und ist intern als gedrosselt gekennzeichnet.
* Nach einem Neustart ist der Durchlauf vorbei. Den zurückgebliebenen Zwangsmodus macht die Akku-Steuerung wie immer rückgängig.

**Schonend für das EEPROM des Deye.** Innerhalb einer Richtung schreibt der Durchlauf nur die Leistung: beim Entladen Register 143, beim Laden 126 und 128. Den ganzen Satz mit den zwölf Zeitfenster-Registern schreibt er nicht jedes Mal neu. Ein voller Durchlauf mit 2 × 10 Stufen kostet so knapp 80 Schreibvorgänge statt über 300. Die Karte zählt sie mit.

### Gegenprobe mit dem Netzzähler

Alle Wirkungsgrade beruhen auf den Messungen des Deye selbst. Ob dessen AC-Messung stimmt, prüft der Durchlauf gegen den **Eltako-Netzzähler**, ein unabhängiges, geeichtes Gerät. Zwischen zwei Stufen springt die AC-Leistung des Deye um Kilowatt, der Hausverbrauch bleibt annähernd gleich. Der Netzzähler sieht also

```text
Netz = Hausverbrauch − g · AC_Deye
```

Die Steigung der Ausgleichsgeraden über alle fertigen Stufen ist `−g`. Ist `g` größer als 1, meldet der Deye weniger AC-Leistung, als wirklich fließt. Die Seite zeigt die Abweichung mit Unsicherheit und Streuung des Hausverbrauchs. Daraus ergibt sich der gegengeprüfte Wirkungsgrad: beim Entladen η · g (AC ist der Ausgang), beim Laden η / g (AC ist der Eingang). Nötig sind mindestens drei Stufen über 2 kW Spanne mit je mindestens fünf Runden mit frischem Netzzählerwert.

Die Batterieseite des Deye lässt sich so nicht prüfen: Sie geht durch keinen anderen Zähler. Läuft während des Durchlaufs PV, steckt deren Schwankung im Netzwert, und die Seite warnt. **Am besten nachts laufen lassen.**

`GET /api/deye/eff/curve` liefert Kurve und Durchlauf als JSON:

| Feld | Bedeutung |
| --- | --- |
| `lo` | Untergrenzen der 29 Stufen in W |
| `dis`, `chg` | je Stufe `[Wh hinein, Wh heraus, Sekunden]`; Entladen: hinein = Akku + PV, heraus = AC; Laden: hinein = AC, heraus = Akku |
| `idle` | Leerlauf `[Wh aus dem Akku, Wh am AC, Sekunden]`, `idle_w` die Schwelle (50 W) |
| `start` | Unix-Zeit der ersten gezählten Runde |
| `nvs_free` | freie NVS-Einträge (je 32 Byte) |
| `sweep` | `state` (0 nie gelaufen, 1 läuft, 2 fertig, 3 abgebrochen), `why`, `cur`/`n` Stufe, `paused`, `elapsed`/`left`/`step_s` in s, `writes`, die Einstellungen und `steps[]` mit `m` (1 Laden, 2 Entladen), `st` (0 offen, 1 schwingt ein, 2 misst, 3 fertig, 4 übersprungen), `t` Soll-W, `n` Runden, `in`/`out`/`ac`/`pv` Mittel in W, `ng`/`grid`/`acg` die Runden mit Netzzählerwert und deren Mittel, `soc0`/`soc1` |

`POST /api/deye/eff/curve?cmd=sweep&dirs=1|2|3&p=1000,2000,…&dwell=s&settle=s&smin=%&smax=%` startet den Durchlauf (1 = Entladen, 2 = Laden, 3 = beides), `?cmd=stop` bricht ihn ab und schreibt Normal, `?cmd=reset` leert die Kurve. Abgelehnte Anfragen antworten mit `{"ok":false,"err":"…"}`. Die Kommas in `p` gehören roh in die Adresse; der Webserver des ESP dekodiert Abfrageparameter nicht, nimmt aber auch `%2C` an.

## Register selbst untersuchen

Wenn du eigene Register finden oder eine Vermutung prüfen willst, ist das Werkzeug unter `http://<ip-des-geräts>/deye` genau dafür da.

**Register-Probe** — irgendeinen Adressbereich lesen. Neben dem Rohwert steht bei bekannten Adressen auch eine Deutung in Klartext. Gute Startpunkte:

| Adresse / Anzahl | Zeigt |
| --- | --- |
| `142` / `6` | Betriebsart, Energy Mode, Solar Sell |
| `148` / `12` | die Zeiten und Leistungen der sechs Zeitfenster |
| `166` / `12` | die Ziel-Ladezustände und die Netzlade-Freigaben |

**Ein Register schreiben** — für Versuche mit einzelnen Adressen.

**Bereich sichern und zurückschreiben** — ein Adressbereich wird komplett gelesen und als CSV-Datei gespeichert (Spalten `addr;value;hex;signed;name;interp`), die man in Excel öffnen kann. Dieselbe Datei lässt sich später wieder einspielen.

> [!CAUTION]
> Beim Zurückschreiben **vorher alle Zeilen löschen, die nicht geschrieben werden sollen.** Messwerte und Statusregister sind meist nur lesbar; ein Schreibversuch führt zu Fehlern oder unerwartetem Verhalten. Eine gesicherte Datei enthält immer beides — Einstellungen und Messwerte.

Im Repository liegen als Nachschlagewerk: [`deye-register-map.csv`](https://github.com/FMDHET/deye-inverter-display-esp32-p4/blob/main/deye-register-map.csv) mit Kommentaren und `register tables/Deye_SG04LP3.json`.

## Was hier noch offen ist

Die Register für das Zwangsladen sind durch Vergleichen gefunden worden: Zustand aufnehmen, im Wechselrichter-Menü etwas umstellen, wieder aufnehmen, Unterschiede ansehen. Die beiden entscheidenden Aufnahmen liegen im Repository:

* [`docs/register-dumps/laden-soc100.csv`](https://github.com/FMDHET/deye-inverter-display-esp32-p4/blob/main/docs/register-dumps/laden-soc100.csv) — während der Zwangsladung: Ziel-Ladezustände auf 99 %
* [`docs/register-dumps/entladen-soc13.csv`](https://github.com/FMDHET/deye-inverter-display-esp32-p4/blob/main/docs/register-dumps/entladen-soc13.csv) — Normalzustand: dieselben Register auf 13 %

Die Kombination aus 126/127/128 und den Zeitfenster-Registern funktioniert an diesem Gerät zuverlässig. Sie ist aber keine offizielle Schnittstelle, und es ist gut möglich, dass es einen saubereren Weg gibt. Wer einen findet: gerne melden.
