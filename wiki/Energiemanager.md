# Energiemanager

Der Energiemanager plant den Deye-Akku nach dem **dynamischen Strompreis** (Tibber), der **PV-Prognose** und dem **gelernten Hausverbrauch**. Er lädt in billigen Viertelstunden aus dem Netz, hält die Energie für teure Spitzen zurück und sperrt dabei auf Wunsch die Entladung des BYD am Fronius, damit der nicht in den Deye speist.

Bedient wird er im Tab **„Energiemanagement“** auf `http://<ip-des-geräts>/deye`, per REST-API unter `/api/em/…` und per MQTT mit Home-Assistant-Discovery.

> [!IMPORTANT]
> Ab Werk steht der Energiemanager auf **„Aus“**. „Nur planen“ zeigt, was er tun würde, ohne einzugreifen. Erst **„Automatik“** steuert den Deye — und den BYD nur, wenn „BYD-Entladung sperren erlaubt“ eingeschaltet ist.

## Betriebsarten

| Betriebsart | Daten holen | Plan | Deye | BYD |
| --- | --- | --- | --- | --- |
| Aus | ja | nein | unberührt | unberührt |
| Nur planen | ja | ja | unberührt | unberührt |
| Automatik | ja | ja | lädt / hält nach Plan | Entladesperre, wenn erlaubt |

Preise, Prognose und Lastprofil laufen in jeder Betriebsart: Die Seite zeigt sie immer, und das Lastprofil lernt weiter.

## Datenquellen

| Was | Quelle | Wie oft |
| --- | --- | --- |
| Strompreis (Endpreis inkl. Netzentgelt, Abgaben, Steuer) | Tibber, `priceInfo(resolution: QUARTER_HOURLY)` | nach dem Start, um 00:05, ab 13:00 halbstündlich bis die Preise für morgen da sind, sonst alle 6 h |
| Ersatz, wenn Tibber nicht antwortet | Energy-Charts (Börsenpreis DE-LU); Endpreis = Börse × 1,19 + Aufschlag, den die Firmware aus dem letzten Tibber-Abruf lernt (sonst 20 ct) | höchstens alle 2 h |
| Börsenpreis und Strommix mit eigenem Schlüssel (optional) | [ENTSO-E-Transparenzplattform](https://transparency.entsoe.eu/) (`web-api.tp.entsoe.eu`), Gebotszone DE-LU, alles je Viertelstunde für heute und morgen: Day-Ahead-Preise (A44), Erzeugungsprognose Sonne, Wind an Land und auf See, day-ahead und intraday (A69), Lastprognose (A65). Endpreis wie bei Energy-Charts. Eine Preisprognose über morgen hinaus gibt es dort nicht | Preise wie Tibber; Wind/Sonne/Last alle 3 h, ab 12:00 alle 45 min bis morgen da ist — drei Abfragen je Runde |
| Preis**prognose** für die Tage danach | [EPEX Predictor](https://epexpredictor.batzill.com/docs) (`/prices?region=DE`), sechs Tage ab heute 00:00; bis `knownUntil` die echten Day-Ahead-Preise, danach Vorhersage. Endpreis wie bei Energy-Charts. Schließt an die Tibber-Preise an, überschreibt sie nie. Abschaltbar | alle 3 h, neuer Tag um 00:05 |
| Strommix (Anteil Erneuerbare, Sonne, Wind an Land/auf See) | Energy-Charts `ren_share_forecast` | alle 3 h |
| Wetter für die PV-Prognose | Open-Meteo, je Viertelstunde: Globalstrahlung, Diffusstrahlung, Direktnormalstrahlung, Temperatur, Wind; stündlich Schneehöhe. Eine Abfrage für alle Felder, sechs Tage (ab dem dritten von Open-Meteo aus Stundenwerten interpoliert) | stündlich |
| Zweite PV-Prognose, nur zum Vergleich | Deutscher Wetterdienst, Stationsprognose MOSMIX, über [Bright Sky](https://brightsky.dev/) (`api.brightsky.dev`, ohne Schlüssel): stündlich Globalstrahlung, Temperatur, Wind der nächstgelegenen Station | stündlich |
| Hausverbrauch | eigener Messwert, je Viertelstunde in den Langzeitspeicher; Profil = Durchschnitt der letzten ~6 Wochen | laufend |

**Rangfolge der Preise, je Viertelstunde:** Tibber vor Energy-Charts vor EPEX Predictor. Energy-Charts wird geholt, wenn Tibber fehlt oder ausfällt, und ab 13:00 auch dann, wenn Tibber die Preise für morgen noch nicht hat — die Auktionsergebnisse können dort früher stehen. Ein Tibber-Preis wird nie durch einen anderen ersetzt.

**Mit ENTSO-E-Schlüssel** (Tab „Einstellungen“, Karte „Tarif & Einspeisung“) nimmt ENTSO-E den Platz von Energy-Charts ein: Der Börsenpreis wird zuerst dort geholt, Energy-Charts nur noch, solange ENTSO-E ausfällt. Auch Wind, Sonne und Last kommen dann von ENTSO-E. Die Anteile in Prozent rechnet die Firmware selbst (Sonne + Wind geteilt durch die Lastprognose, ohne Biomasse und Wasser — „Erneuerbare“ liegt deshalb einige Punkte unter der Zahl von Energy-Charts, wie beim SMARD-Ersatz). Nach zwei Fehlschlägen in Folge fragt die Firmware wieder Energy-Charts, und wenn das auch ausfällt, SMARD. Der Schlüssel liegt wie der Tibber-Token im NVS und in der Einstellungssicherung und wird nicht wieder ausgegeben. Man bekommt ihn kostenlos: auf der Transparenzplattform registrieren, per E-Mail den „Restful API access“ beantragen, dann im Konto unter „Web API Security Token“ erzeugen.

**Datenquellen** (aufklappbar unter dem Diagramm „Preise & Plan“): je Quelle der Zustand („✓ erreichbar“, „✕ nicht erreichbar“ mit Fehlertext, „⏸ gebremst“ bei HTTP 429, „… wird geholt“), die letzte gute Antwort, der nächste Abruf und was die Antwort abdeckt (nur heute / heute + morgen). Die Kopfzeile sagt auch zugeklappt, ob alle erreichbar sind. „Nur heute“ bei Energy-Charts ist am Nachmittag normal: Morgen veröffentlicht Energy-Charts meist erst am Abend, für heute nur 00–24 Uhr UTC (also ab 01:00 bzw. 02:00 Ortszeit).

Die Erzeugungsprognose in GW (Wind an Land, Wind auf See, Sonne) holt die Firmware je Art zweimal: „day-ahead“ und danach „intraday“. Day-ahead liefert für heute nur, bis am Nachmittag die Prognose für morgen erscheint, danach nur noch morgen. Intraday deckt heute ab und überschreibt day-ahead dort mit den neueren Zahlen. Ein leerer Wert überschreibt nie einen bekannten. Eine Runde sind sechs Abfragen im Minutenabstand, gut 5 Minuten. Die Sonne kommt zuerst, nach einem Neustart steht sie nach knapp 2 Minuten. Nach einem Neustart erscheint außerdem jede Art schon mit ihrem day-ahead-Teil, damit der Plan nicht minutenlang ohne Sonne oder Wind dasteht. Danach wird erst mit beiden Teilen umgeschaltet, sonst verschwände abends kurz der heutige Tag.

Energy-Charts begrenzt die Abfragen streng (HTTP 429). Die Firmware fragt dort deshalb selten und wartet nach einem 429 mindestens eine Stunde. Echte Tibber-Preise werden nie von der Energy-Charts-Schätzung überschrieben.

Jeder HTTPS-Abruf braucht für den TLS-Handshake rund 45 kB freien internen Speicher. Der freie Speicher schwankt im Betrieb um 10–15 kB (gemessen 38–52 kB). Deshalb wartet ein Abruf bis zu 30 s auf einen günstigen Moment. Klappt es in der Zeit nicht, zeigt die Seite „verschoben, Speicher gerade knapp“ statt „keine Verbindung“, und der Abruf wird später wiederholt.

**Der Tibber-Token** wird im Tab „Energiemanagement“ eingetragen. Er liegt im NVS, ist in der Einstellungssicherung enthalten (wie die WLAN-Passwörter) und wird über keine Schnittstelle wieder ausgegeben — die Seite zeigt nur „gesetzt“.

## PV-Prognose und Kalibrierung

Für jedes PV-Feld (bis zu sechs) werden **kWp, Neigung und Ausrichtung** (Kompassgrad: 0 Nord, 90 Ost, 180 Süd, 270 West) eingetragen, optional die **AC-Grenze** des Wechselrichters (0 = keine), dazu der **Standort** (Ortssuche im Tab) und die **Messung**, die dieses Feld erfasst: ein Modbus-TCP-Gerät (z. B. der Wechselrichter „Ost“) oder die eigenen PV-Strings des Deye.

Das Modell ist das des Betreibers (seine Home-Assistant-Sensoren, übernommen am 2026-10-22). Die Firmware rechnet es je Feld und Viertelstunde selbst, aus dem Wetter am Standort:

| Schritt | Verfahren |
| --- | --- |
| Sonnenstand | Spencer (Deklination, Zeitgleichung), zur Mitte der Viertelstunde |
| Einstrahlung auf die Modulebene | HDKR (Hay-Davies-Klucher-Reindl) aus GHI, DHI, DNI; Bodenreflexion mit Albedo 0,2, bei mehr als 1 cm Schnee 0,65 |
| Reflexionsverlust | Martin-Ruiz-IAM (a_r 0,16), nur auf den Direktanteil |
| Zelltemperatur | Faiman: T_Zelle = T_Luft + POA / (25 + 6,84 · Wind) |
| Modulwirkungsgrad | Huld (PVGIS-Koeffizienten c-Si) |
| Verluste | 8 % pauschal (Faktor 0,92) |
| Schnee | unter 60° Neigung: > 5 cm × 0,05, > 2 cm × 0,3, > 0,5 cm × 0,7; die Fassade nicht |

```text
P = min(kWp × POA/1000 × η_Huld × 0,92 × Schneefaktor × Korrekturfaktor, AC-Grenze)
```

Weil das Wetter für alle Ausrichtungen dasselbe ist, genügt **eine** Abfrage für alle Felder, und eine geänderte Ausrichtung wird sofort aus dem gespeicherten Wetter neu gerechnet. Die Host-Tests prüfen die Firmware gegen eine Python-Fassung des Modells (auf 0,5 % genau); „Prognose testen“ im Browser rechnet dasselbe Modell. Anders als in Home Assistant kommen Temperatur und Wind nur von Open-Meteo, nicht von der eigenen Wetterstation.

Der **Korrekturfaktor** lernt sich selbst: Jeden Tag vergleicht die Firmware die gemessene mit der vorhergesagten Energie je Messung (Felder an derselben Messung zählen gemeinsam) und zieht den Faktor um 20 % der Abweichung nach, begrenzt auf 0,3…1,5. Gezählt wird ein Tag nur, wenn die Messung mindestens 70 % der vorhergesagten Energie abgedeckt hat. Darin stecken dann Verschattung und Verschmutzung. Die AC-Grenze gilt schon vor dem Vergleich: In Stunden, in denen der Wechselrichter abregelt, liefert er genau die Grenze, die Prognose sagt genau die Grenze. Der Faktor lernt dann nicht, das Feld bringe zu wenig. Ein Faktor über 1 hebt die Prognose nie über die Grenze. Ändert sich die Geometrie eines Felds oder sein Messgerät, beginnt sein Faktor wieder bei 1,0. Ein Feld merkt sich sein Messgerät an IP-Adresse, Port und Slave-ID, nicht am Platz in der Geräteliste: Rückt das Gerät dort an eine andere Stelle, laufen Faktor und Tageskurve weiter. Fehlt es in der Liste, ruht die Messung, bis es wieder da ist ([Einstellungen](Einstellungen#mod-tcp--geräte-im-netzwerk)).

### Open-Meteo und DWD nebeneinander

Beide PV-Diagramme zeigen neben Open-Meteo eine zweite, gestrichelte Prognose aus den Daten des Deutschen Wetterdienstes und dazu den Messwert. Beide Prognosen rechnen mit demselben PV-Modell, demselben Korrekturfaktor und derselben AC-Grenze. **Der Plan und das Lernen des Korrekturfaktors verwenden weiterhin nur Open-Meteo.** Weil der Faktor an Open-Meteo gelernt ist, hat Open-Meteo im Vergleich einen kleinen Heimvorteil.

- Verwendet wird die Stationsprognose MOSMIX, nicht das Wettermodell ICON: Open-Meteo rechnet für Deutschland in der Standardeinstellung selbst mit ICON, die Kurven wären fast deckungsgleich.
- MOSMIX liefert nur Stundenwerte der Globalstrahlung. Die Firmware verteilt sie nach dem Sonnenstand auf die Viertelstunden und schätzt den Diffusanteil (Erbs). Die Schneehöhe kommt von Open-Meteo.
- Für vergangene Stunden liefert der Dienst Messwerte statt der Prognose. Die Firmware übernimmt deshalb nur Prognosewerte und merkt sich die des laufenden Tages, auch über einen Neustart hinweg. Fehlt der Vormittag (erster Start, Stromausfall), bleibt die DWD-Tagessumme für heute leer.
- Übertragen wird der Standort, auf zwei Nachkommastellen gerundet (etwa 1 km).

„Prognose testen“ in den Einstellungen rechnet die Vorschau direkt im Browser, noch ohne Kalibrierung.

### Gemessen gegen Prognose

Die Firmware hält für den laufenden Tag je PV-Feld und Viertelstunde fest, wie viel Energie gemessen wurde und wie viel der Viertelstunde die Messung abgedeckt hat. Grundlage ist dieselbe Messung wie für die Kalibrierung.

* **PV-Prognose:** Die schwarze Linie „gemessen (Summe)“ liegt über der gestapelten Prognose. Der Tooltip zeigt je Feld Prognose und Messung.
* **PV-Tagesenergie:** Ist kumuliert (Fläche) gegen Prognose kumuliert (Linie), je Tag ab Mitternacht. Verglichen werden nur Felder mit eigener Messung. Darüber stehen Ist und Prognose bis jetzt, der Anteil in % und die Prognose für den ganzen Tag. Die Prognose ist die aktuelle, stündlich neu geholte und kalibrierte, nicht die vom Morgen.
* **Nachts:** Die Fronius-Wechselrichter schalten nach Sonnenuntergang ab und antworten nicht mehr. Wenn die Prognose Nacht sagt, zählt ein schweigender Wechselrichter als 0 W gemessen. Tagsüber bleibt er eine Lücke.
* **Lücken:** Fehlt Messung (Display aus, Wechselrichter tagsüber nicht erreichbar), ist Ist zu niedrig. Die Seite sagt das dann: „Messung lückenhaft (x % des Tages erfasst)“.
* **Neustart:** Der Tagesverlauf liegt in einem PSRAM-Bereich, der beim Start nicht gelöscht wird (`CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY`). Ein Software-Neustart oder ein OTA übersteht er, gültig nur mit Kennung, Prüfsumme und gleichem Datum. Ein Stromausfall löscht ihn. Wechselt ein Feld die Messung, beginnt sein Verlauf neu; eine geänderte Ausrichtung behält ihn.

## Der Plan

Alle 15 Minuten (und sobald neue Preise oder eine neue Prognose da sind) plant die Firmware vom aktuellen Viertel bis zum Ende der bekannten Preise — mit der Preisprognose bis zu sechs Tage ab heute 00:00 (bis Build 402: 48 Stunden). Je Viertelstunde gibt es drei Aktionen: „Neue Preise" heißt: Der **Inhalt** der veröffentlichten Preisreihe hat sich geändert. Die Reihe trägt dafür eine Versionsnummer. Ergänzt Energy-Charts den morgigen Tag, während der Zeitstempel von Tibber gleich bleibt, wird trotzdem sofort neu geplant.

| Aktion | Deye | wie |
| --- | --- | --- |
| Normal | Überschuss lädt, Bedarf entlädt | — |
| Halten | entlädt nicht, nimmt aber Überschuss auf | über die Zähler-Emulation, ohne Registerschreiben |
| Laden | lädt zusätzlich mit der eingestellten Leistung aus dem Netz | Zwangsladung mit Ziel-SoC |

**Halten wird immer vor Laden versucht:** Es kostet keine Umwandlung, nur den Eigenverbrauch des Deye, der ohnehin anfällt. Laden lohnt sich nur, wenn

```text
billig ÷ (η_Laden × η_Entladen) + Verschleiß + Mindestvorteil < teuer
```

**Prognosepreise.** Ein Schritt, der sich nur durch einen *vorhergesagten* Preis lohnt (Energie für eine Viertelstunde nach `knownUntil` kaufen oder halten), muss zusätzlich den **Aufschlag für Prognosepreise** bringen (Vorgabe 3 ct/kWh). Wird die Prognose zum echten Preis, plant die nächste Viertelstunde ohne Aufschlag neu. Im Diagramm sind Prognosepreise blass gezeichnet und mit „Prognose“ abgegrenzt; die Ansicht „6 Tage“ zeigt alles.

**Höchstpreis Netzladen.** Über diesem Endpreis wird nie aus dem Netz geladen, weder Deye noch BYD (0 = keine Grenze). Halten bleibt erlaubt.

**Rechenaufwand.** Über sechs Tage braucht ein Plan auf dem Gerät gut eine Sekunde (Dezember 2026: 553 Viertelstunden, 1,4 Mio. simulierte Viertelstunden, 1,4 s). Der Planer gibt zwischendurch die CPU ab und hat ein festes Budget (4 Mio. simulierte Viertelstunden); reicht es nicht, gilt der bis dahin beste Plan — gültig und nie teurer als „nichts tun“, nur weniger verfeinert. Die Infozeile sagt es dann. Eine Begrenzung der Suche auf 48 h vor einer teuren Stunde wurde verworfen: Auf echten Preisen mit großen Tagesschwankungen spart gerade das Volltanken in der billigsten Nacht der Woche am meisten.

Die Wirkungsgrade stammen aus der Messung dieses Wechselrichters (fester Verlust ~0,13 kW plus ein quadratischer Anteil). **Eigenverbrauch:** Der Deye läuft immer und braucht rund 60 W, auch beim Halten, denn dann regelt er nur seine Abgabe auf 0 W. Den Wert misst die Firmware selbst (Wirkungsgradkurve, Abgabe unter 50 W). Im Plan kommt er aus dem Akku, solange der Energie hat, bei leerem Akku aus dem Netz und beim Laden aus der Ladeleistung. Unter 0,15 kW Abgabe steigt der Verlust von diesem Eigenverbrauch bis zur Messkurve an. Bis Build 414 zählte der Plan beim Halten keinen Eigenverbrauch, beim Entladen aber schon ab dem ersten Watt die vollen ~0,13 kW. Dadurch sah Halten genau dort billig aus, wo die Sonne den Verbrauch fast deckt, etwa am 2026-12-04 um 09:00 bei 98 ct. **Mindestmenge:** Halten muss mindestens 50 Wh im Akku behalten, Laden mindestens 0,2 kWh aufnehmen. Ladeslots, die weniger aufnehmen, entfallen, wenn sie weniger als 0,5 ct bringen. Vorher hielt der Plan einzelne Viertelstunden um Bruchteile eines Cents oder lud bei vollem Akku alle paar Viertelstunden ein paar Wh nach. Für langes Halten über eine Brücke probiert der Planer auch einen ganzen billigen Block (1 h, 4 h) am Stück zu laden, weil der Eigenverbrauch über die Brücke feste Kosten sind, die ein einzelner Ladeslot allein nicht trägt. Die PV-Prognose geht vorsichtig mit 80 % ein, damit nicht aus dem Netz geladen wird, was die Sonne ohnehin bringt. **Nach dem Ende der Preise** rechnet der Plan mit PV-Prognose und Verbrauchsprofil weiter, bis die Wetterprognose endet (morgen 24 Uhr), und danach bis 48 h ab jetzt mit „morgen wie heute“ (PV derselben Viertelstunde einen Tag vorher). Entscheidungen fallen dort keine, aber daraus ergibt sich, was Energie am Ende der Preise wert ist: nur so viel, wie sie danach an Netzbezug spart, zum Median-Preis. Was selbst danach noch im Akku steckt, zählt nur zum **unteren Quartil** der bekannten Preise. So weit voraus ersetzt eine kWh eher eine billige als eine durchschnittliche. Zum Median hat das an einem Tag mit flachen Preisen nächtliches Halten eines vollen Akkus lohnend aussehen lassen.

* **Sonniger nächster Tag:** Die Sonne füllt den Akku am Morgen ohnehin. Übrige Energie ist dann nur die Nacht bis Sonnenaufgang wert, also wird nur dafür geladen.
* **Trüber nächster Tag:** Der ganze Tag zählt, und günstig zu laden lohnt sich.
* **Viel Sonne heute:** Was heute hereinkommt und morgen reicht, wird nicht im Voraus gekauft, und der Abend hortet nichts unnötig.
* **Ohne Prognose** dahinter gilt wie früher ein fester Wert je kWh (Median-Preis).

**Sättigung:** Ab 90 % SoC nimmt der Akku im Modell linear weniger auf, bei 100 % nur noch 20 % der Ladeleistung (Konstantspannungsphase). Das gilt für PV und Netz gleichermaßen und wird innerhalb der Viertelstunde exakt aufintegriert. Der Plan rechnet also nicht damit, die letzten Prozent mit voller Leistung zu laden, und fängt früh genug an.

Der Planer ist ein „Simulieren-und-Übernehmen“-Verfahren: Er nimmt die teuerste Viertelstunde mit Netzbezug, probiert für jede billigere davor Halten, 0,25 kWh mehr Laden oder die ganze Viertelstunde mit voller Ladeleistung, simuliert neu und übernimmt den besten Zug, wenn er mehr als den Mindestvorteil spart. Der Zug „volle Viertelstunde“ ist nötig, weil der Eigenverbrauch des Wechselrichters beim Laden (~0,1 kW) einen ersten 0,25-kW-Schritt halb auffrisst. Ohne ihn blieb eine billige Viertelstunde ungenutzt, und später wurde teurer zugekauft. Was zu viel ist, nimmt das Zurücknehmen Schritt für Schritt wieder weg. Gegen einen exakten Optimierer erreicht er in Tests 94–99 % der möglichen Ersparnis, in 50–160 Durchgängen.

## Verlauf: was wirklich war

Der Plan beginnt immer bei der laufenden Viertelstunde. Damit im Diagramm „Preise & Plan“ die Vergangenheit nicht verschwindet, schreibt die Firmware am Ende jeder Viertelstunde einen Eintrag in einen eigenen 1-MB-Bereich im Flash (0xB00000, `emhist`, data 0x41, 32 Byte je Viertelstunde, Platz für rund 340 Tage; danach fallen die ältesten weg). Darin stehen:

* Deye-SoC und BYD-SoC am Ende der Viertelstunde
* Mittelwerte von Deye-Akku (+ = Entladen), Netz (+ = Bezug), PV und Hausverbrauch, jeder Wert über die Zeit gewichtet, die er tatsächlich galt (siehe „Messzeit“)
* der Endpreis, der **für diese Viertelstunde** galt; war für sie kein Preis bekannt, bleibt das Feld leer (bis Build 439 konnte der erste Durchlauf einer Viertelstunde ohne Preis den Preis der vorigen eintragen, weil der Preis aus dem vorigen Durchlauf stammte)
* was für die Viertelstunde geplant war (Normal, Halten, Laden), ob der **Plan aktiv** war (Automatik, nicht pausiert) und die Betriebsart
* bei Einträgen ab dieser Firmware zusätzlich: die **Quelle** des Deye-Auftrags, der in der Viertelstunde überwiegend galt (Plan, Preisschwelle, Web, MQTT, Display, …), ob der Wechselrichter ihn **bestätigt** hat, und wie viele der 900 Sekunden Netz, PV und Verbrauch gleichzeitig **gemessen** wurden

**Messzeit.** Jede Abfrage steht für die Zeit von ihrem Zeitpunkt bis zur nächsten Abfrage. Mit genau dieser Zeit werden alle Größen gewichtet: Mittelwerte von PV, Haus, Netz und Akku, die Energien nach Richtung und auch die Auszählung von Plan, Quelle und Bestätigung. Regeln:

* **Gleiche Sekunde:** Wird der Manager mehrmals in derselben Sekunde geweckt (etwa auf Anforderung aus dem Web), ist das **eine** Messung; die späteren Werte ersetzen die früheren, Zeit kommt keine hinzu. Bis Build 439 zählte jeder weitere Durchlauf 10 s – bei 3,6 kW Bezug 10 Wh zu viel je Aufruf.
* **Ungleiche Abstände:** Eine Messung, die 10 s galt, zählt zehnmal so viel wie eine, die 1 s galt. Früher bekamen PV und Haus einen einfachen Mittelwert über alle Abfragen.
* **Viertelstundengrenze:** Ein Abstand über die Grenze wird geteilt; die Sekunden vor der Grenze gehören zur alten, die danach zur neuen Viertelstunde (mit dem Wert, der in dieser Zeit galt).
* **Erste Messung, Lücken:** Die erste Messung nach dem Start zählt erst, wenn die nächste kommt. Liegt die nächste Abfrage mehr als 60 s später (Aufgabe hing, Uhr vorgestellt), zählt die Messung davor nur 10 s – eine Pause ist keine Messung. Geht die Uhr zurück, zählt die Messung davor gar nicht. Eine Viertelstunde hat nie mehr als 900 s.
* Die letzte Messung vor einem Neustart zählt nicht; die laufende Viertelstunde geht beim Neustart ohnehin verloren.

Quelle und Bestätigung werden **als Paar** gezählt: Es gilt das Paar, das in der Viertelstunde am längsten galt (bei Gleichstand das mit der schlechteren Bestätigung). Früher wurden beide getrennt ausgezählt; aus 40-mal „Plan, fehlgeschlagen", 30-mal „Web, bestätigt" und 20-mal „MQTT, bestätigt" wurde so „Plan, bestätigt". Lehnt die Deye-Steuerung den Ladeauftrag des Plans ab, steht „Plan, fehlgeschlagen" im Verlauf. Diese Ablehnung gilt nur, solange der Plan es weiter versucht: Nach einem Wechsel auf Handbetrieb, Pause oder „Nur planen" zählt wieder der Auftrag, der wirklich im Wechselrichter steht.

„Plan aktiv" hieß im CSV bisher `ausgefuehrt`. Das war zu viel versprochen: Das Kennzeichen steht auch dann, wenn der Deye den Ladeauftrag abgelehnt hat, und es fehlt, wenn eine Ladung über die Preisschwelle lief. Ob ein Auftrag wirklich galt, sagen Quelle und Bestätigung; belegen lässt sich eine Ladung zusätzlich an der gemessenen Akkuleistung. Die neuen Angaben stehen in Bits des 32-Byte-Eintrags, die ältere Firmware immer mit null geschrieben hat. Ältere Einträge bleiben lesbar und zeigen dort „nicht aufgezeichnet" (leere CSV-Felder), die Formatversion ist unverändert.

**Zweiter Eintrag je Viertelstunde (Beiwerk).** Der 32-Byte-Eintrag ist voll. Was nicht mehr hineinpasst, steht in einem zweiten 32-Byte-Eintrag je Viertelstunde in einem eigenen Flash-Bereich hinter der letzten Partition (0xC00000, `emside`, 1,125 MB, zur Laufzeit eingebunden wie `emhist`; die Partitionstabelle ändert sich nicht). Er wird über die Zeit der Viertelstunde gefunden und enthält:

* den **BYD-Auftrag**, der überwiegend galt: Quelle (Plan, Preisschwelle, Web, MQTT, Display, Sperre von Hand, Rücknahme), Art (Entladesperre, Zwangsladen, Zwangsentladen) und ob der Fronius ihn **bestätigt** hat (zurückgelesen). Gezählt wird wie beim Deye das zusammen beobachtete Tripel. „Bestätigt" heißt: Die Register stehen so; ob Energie floss, zeigen die Leistungen.
* die **Messzeit je Größe**: wie viele der 900 Sekunden Netz, PV, Verbrauch und Deye-Akku jeweils für sich gemessen wurden (15-s-Schritte)
* die **Netzenergie nach Richtung** in Wh, bei jeder Abfrage aufsummiert: Bezug und Einspeisung über die eigene Messzeit des Netzzählers, dazu dieselben beiden und Defizit/Überschuss des Hauses gegen PV über die Zeit, in der Netz, PV und Verbrauch gleichzeitig vorlagen

**Zuordnung zum Haupteintrag.** Nach einer Uhrkorrektur kann dieselbe Viertelstunde zweimal geschrieben werden. Fiel beim zweiten Mal zwischen den beiden Schreibvorgängen der Strom aus, fand die Abfrage bisher den neuen Haupteintrag und den **alten** zweiten Eintrag – beide mit gültiger Prüfsumme, aber aus verschiedenen Viertelstunden. Der zweite Eintrag nennt deshalb jetzt die Schreibnummer seines Haupteintrags (neue Formatversion 2 des zweiten Eintrags; die sechs Energien stehen dafür in 13 Bit mit einer Einheit je Eintrag: bis 8190 Wh je Viertelstunde, also rund 32 kW im Mittel, weiterhin auf 1 Wh genau, darüber gröber). Passt die Nummer nicht, gelten die Zusatzdaten als **nicht aufgezeichnet**. Zweite Einträge von Build 439 (Version 1) tragen keine Nummer und werden wie bisher über die Zeit zugeordnet.

Der Hauptverlauf bleibt Byte für Byte, wie er war. Eine ältere Firmware (nach einem Zurückgehen) liest ihn unverändert und schaut in den neuen Bereich nie hinein. Viertelstunden ohne zweiten Eintrag – alles vor diesem Stand und alles, was eine ältere Firmware zwischendurch schreibt – zeigen in den neuen Feldern „nicht aufgezeichnet". Der Bereich fasst 32768 Viertelstunden (rund 340 Tage, so viel wie der Hauptverlauf); geschrieben wird einmal je Viertelstunde, ein 4-kB-Sektor wird alle 32 Stunden gelöscht, jeder einzelne also etwa einmal im Jahr. Lässt sich der Bereich nicht einbinden, läuft der Hauptverlauf ohne ihn weiter.

Das Diagramm zeigt links von „jetzt“ den **gemessenen** SoC (Linie in Schriftfarbe) und den Lade-/Haltestreifen aus dem Verlauf, rechts davon den **erwarteten** SoC aus dem Plan. Ein Streifen, der nur geplant und nicht ausgeführt wurde (Schattenbetrieb, Handbedienung), ist blass. Im Tooltip steht dann „nur geplant“.

**Abruf und Export.** `/api/em/hist` liefert jeden noch gespeicherten Zeitraum. Die Firmware merkt sich je Flash-Sektor (128 Viertelstunden) die früheste und späteste Zeit und liest nur die passenden Sektoren, auch nach Lücken, einer zurückgestellten Uhr (die spätere Aufzeichnung gilt) und nach dem Überlauf des Rings. Bis Build 432 fand die Suche nur, was höchstens `2 × n + 128` Einträge zurücklag. Unter dem Diagramm „Preise & Plan“ lässt sich der Verlauf als **CSV-Datei** laden (heute, 7 Tage, 31 Tage, alles): je Viertelstunde eine Zeile mit Ortszeit und UTC-Versatz, Lücken bleiben als leere Zeilen sichtbar. Damit kann man einen vergangenen Tag am Rechner mit anderen Einstellungen durchspielen. Nicht im Verlauf stehen die Prognosen, die zum Planungszeitpunkt galten, und die geplante Ladeleistung.

### Ersparnis (Schätzung)

Die Karte „Ersparnis“ rechnet je Tag aus dem Verlauf: **bezahlt** (Netzbezug × Preis − Einspeisung × Vergütung), **ohne Akkus** (derselbe Tag nur mit PV und Netz), **gespeichert** (Änderung des Akkuinhalts, bewertet mit dem Akkustrompreis) und **gespart** = ohne Akkus − (bezahlt − gespeichert). Das sollte man beim Lesen wissen:

* **Anfangswert.** Der Verlauf speichert den SoC am *Ende* einer Viertelstunde. Als Anfangswert des Tages gilt deshalb der Endwert von 23:45 des Vortags, sonst fehlte, was zwischen 00:00 und 00:15 geladen wurde. Fehlt dieser Wert oder der letzte des Tages, steht hinter dem Tag **SoC-Lücke**; „gespeichert“ nimmt dann den nächstliegenden Wert innerhalb des Tages.
* **Datenabdeckung.** Ein Tag hat 92, 96 oder 100 Viertelstunden (Zeitumstellung), berechnet aus den beiden lokalen Tagesgrenzen. Sind weniger aufgezeichnet, steht es dahinter, etwa **(88/96)**. Heute zählt gegen die bereits abgelaufenen Viertelstunden.
* **Gemessene Zeit.** Der Mittelwert einer Viertelstunde ist nur dann eine Viertelstunde Energie wert, wenn die Zähler die meiste Zeit geantwortet haben. Der Verlauf hält deshalb fest, wie viele Sekunden Netz, PV und Verbrauch gleichzeitig vorlagen (jede Abfrage zählt die Zeit bis zur nächsten, höchstens 60 s; vor einer längeren Pause 10 s; mehrere Abfragen in derselben Sekunde zählen einmal, siehe „Messzeit“ im Verlauf). Ab 90 % zählt die Viertelstunde voll, darunter nur mit der gemessenen Zeit, unter 10 % gar nicht. Ein Zähler, der in einer stillen Viertelstunde ein einziges Mal 8 kW meldet, ergibt so nichts statt 2 kWh. Hinter dem Tag steht dann etwa **gemessen 93 %**, die Einzelheiten zeigt der Tooltip. Einträge älterer Firmware kennen die Angabe nicht und zählen wie bisher voll.
* **Jede Größe über ihre eigene Messzeit.** Für Viertelstunden mit zweitem Eintrag (siehe Verlauf) gilt die 90-%-Regel nicht mehr, und es wird nichts hochgerechnet: Bezug, Einspeisung und ihre Kosten bzw. Erlöse zählen über die Zeit, in der der Netzzähler geantwortet hat, auch wenn PV oder Verbrauch fehlten. Der Vergleich mit „ohne Akkus" (und damit „bezahlt" und „gespart") nimmt nur die Sekunden, in denen alle drei vorlagen, denn nur gleiche Zeitabschnitte sind vergleichbar. Beispiel: 450 s alles gemessen bei 2 kW Bezug, danach fällt PV aus und der Zähler meldet 450 s lang 4 kW. Früher ergab das 3 kW × 450 s = 0,375 kWh; jetzt sind es 0,75 kWh Bezug und 0,25 kWh im Vergleich.
* **Bezug und Einspeisung getrennt.** Wechselt das Netz innerhalb einer Viertelstunde die Richtung (2 kW Bezug, dann 2 kW Einspeisung), war der Mittelwert 0 W: weder Kosten noch Erlös. Mit dem zweiten Eintrag werden beide Richtungen getrennt aufsummiert (im Beispiel je 0,25 kWh). Ältere Viertelstunden kennen nur den Mittelwert; dort heben sich beide weiterhin auf.
* **Viertelstunden ohne Preis.** War für eine Viertelstunde kein Strompreis bekannt, steht sie ohne Preis im Verlauf und geht in keine Geldsumme ein – sie wird nicht mit dem Preis einer Nachbar-Viertelstunde bewertet. Hinter dem Tag steht dann etwa **(1 ohne Preis)**; in der API `slots_noprice`. Die Akkukosten (Akkustrompreis) bekommen ebenfalls den Preis des jeweiligen Zeitpunkts, nicht mehr den der vorigen Runde.
* **Abgeschlossene Tage bleiben stehen.** Ist ein Tag zu Ende, wird sein Ergebnis einmal gespeichert: bezahlt, ohne Akkus, gespeichert, Bezugskosten, Einspeiseerlös, Energien, Abdeckung und die **damalige Bewertung** (Akkustrompreis Deye/BYD, Vergütung, Kapazitäten). Die Karte zeigt für solche Tage dieses Ergebnis, erkennbar an **fest**; der Tooltip nennt die damaligen Werte und, zum Vergleich, was die Werte von jetzt ergäben (in der API `neu`). Eine geänderte Vergütung ändert einen festen Tag nicht mehr. Gespeichert wird nur der gerade abgelaufene Tag und nur, wenn diese Firmware ihn aufgezeichnet hat. **Heute, alle Tage vor diesem Firmware-Stand und Tage, die das Display verschlafen hat, werden weiter mit den Werten von jetzt gerechnet** (ohne „fest"); die Karte nennt diese Werte. Platz ist für 1024 Tagesergebnisse (nach dem ersten Überlauf mindestens 992), im selben Bereich wie der zweite Eintrag: ein Schreibvorgang je Tag, eine Sektorlöschung alle 32 Tage. Für eine Abrechnung taugt die Tabelle weiterhin nicht.

Der Eintrag landet erst am Ende der Viertelstunde im Flash. Bei einem Neustart oder Stromausfall geht nur die gerade laufende Viertelstunde verloren. Geräte ohne den Bereich in der Partitionstabelle binden ihn wie den Langzeitspeicher zur Laufzeit ein.

## Verbrauchsprofil und Langzeitspeicher

Der Hausverbrauch wird je Viertelstunde gemessen (Mittel über die Viertelstunde, nur wenn mindestens 70 % davon Messwerte hatten). Um Mitternacht kommt der Tag in den **Langzeitspeicher**: ein eigener 1-MB-Bereich im Flash (0xA00000, 256 Byte je Tag, Platz für rund 11 Jahre).

* **Profil:** je Viertelstunde der Durchschnitt der letzten 30 Werktage bzw. 12 Wochenendtage (je etwa 6 Wochen), als getrimmtes Mittel. Die höchsten und niedrigsten 10 % fallen weg, sodass Feiertage, Feste oder Urlaub das Profil nicht verbiegen. Bis ein Tagestyp 3 gespeicherte Tage hat, gilt das frühere gleitende Mittel.
* **Neustart und Update:** Der laufende Tag liegt in einem PSRAM-Bereich, der einen Software-Neustart und jedes OTA übersteht. Ein Stromausfall kostet nur den Teil des Tages bis dahin. War das Display über Mitternacht aus, wird der Vortag beim nächsten Start nachgetragen.
* **Ohne Partitionstabelle:** Geräte, die nur per OTA aktualisiert werden, haben den Bereich nicht in ihrer Partitionstabelle. Die Firmware bindet ihn dann zur Laufzeit ein (`esp_partition_register_external`). In `partitions.csv` steht er an derselben Stelle (`loadhist`, data 0x40), für das nächste Flashen per USB.
* **Ansicht:** Die Karte „Verbrauchsprofil“ zeigt die Quelle (Durchschnitt aus n Tagen oder gleitendes Mittel), die Zahl der gespeicherten Tage seit dem ersten und die heute gemessene Kurve.

## Was im Automatikbetrieb passiert

* **Laden:** Zwangsladung mit der geplanten Leistung. Der **Ziel-SoC wird in die Zeitfenster-Register des Deye geschrieben** — der Wechselrichter hört dort von selbst auf, auch wenn das Display ausfällt. Das Fenster ist so lang wie der Ladeblock plus 10 min (höchstens 12 h); danach schaltet die Akku-Steuerung von sich aus auf Normal.
* **Halten:** Die Zähler-Emulation meldet dem Deye `min(Netz − Sollwert, −seine Abgabe)`. Gibt er ab, regelt er dadurch auf 0 W herunter; lädt er aus einem Überschuss, gilt die normale Regelung. Das Halten wird alle 10 s erneuert und **läuft nach 2 min ohne Erneuerung von selbst ab**. Bei veraltetem Zählerwert gilt weiterhin die alte Regel: 0 W.
* **BYD (nur wenn erlaubt):** Während Laden oder Halten wird die Entladung am Fronius gesperrt (SunSpec Model 124: Entladegrenze OutWRte 0 %). Jeder Schreibvorgang wird zurückgelesen. Beim Aufheben stellt die Firmware die vorher gelesenen Werte wieder her (am Gerät: StorCtl_Mod 3, OutWRte 26,04 % ≈ 2 kW).
  Der Symo Hybrid hier kennt **keine Rückfallzeit** (RvrtTms liest 0xFFFF). Die Sperre hebt sich also nicht von selbst auf. Deshalb liegt der Zustand samt Originalwerten im NVS (`em/fsblk`), und nach einem Neustart des Displays wird die Sperre mit den echten Originalwerten aufgehoben (am Gerät geprüft). Fällt das Display ganz aus, bleibt die Sperre bestehen, bis sie im Fronius aufgehoben wird.
* **Du hast Vorrang:** Wird am Display, per MQTT oder auf der Werkbank eine Betriebsart oder Leistung gesetzt, pausiert die Automatik bis zum Ende des laufenden Blocks und überschreibt nichts. Während eines [Leistungsdurchlaufs](Deye-Steuerung#leistungsdurchlauf) ruht sie ebenfalls.
* **Vorrang gilt auch für die Preisschwelle:** Läuft ein Zwangsmodus, den ein Mensch gestartet hat (Display, MQTT, Web, Leistungsdurchlauf), startet „Laden unter X ct" nicht. Erkannt wird das an der Quelle des Auftrags, nicht an Betriebsart und Leistung ([Deye-Steuerung](Deye-Steuerung#wer-hat-den-auftrag-gegeben)).
* **Leistung und Ziel folgen dem Plan auch innerhalb eines Ladeblocks.** Sieht der Plan erst 2 kW und in der nächsten Viertelstunde 5 kW vor, wird nur die Leistung nachgeführt. Die Laufzeit des Blocks beginnt dabei nicht neu.
* **Automatisches Laden pausieren:** Unter „Status" pausiert eine Schaltfläche Plan und Preisschwellen beider Akkus für 1 h, 4 h oder **bis 06:00 Uhr** (`POST /api/em/pause?min=…`, `min=0` hebt auf; `?until_hour=6` = bis zum nächsten 06:00 Uhr). Das Ende für „bis 06:00 Uhr" bestimmt das Display nach der Uhr der Anlage, nicht der Browser: Um 02:00 Uhr gedrückt endet die Pause am selben Morgen um 06:00, um 07:00 Uhr gedrückt am nächsten. Die frühere Schaltfläche „bis morgen 6 Uhr" rechnete in der Zeitzone des Browsers und war auf 24 Stunden begrenzt, endete nachts also zu früh. Vor der Bestätigung steht da, bis wann pausiert wird (Datum und Uhrzeit der Anlage) und welche laufenden Aufträge enden. Sperren und Grenzen von Hand gelten weiter. Die Pause liegt nur im Arbeitsspeicher und **endet bei einem Neustart** des Displays; das steht auch in der Anzeige. `GET /api/em/who` liefert dazu `pause_until`, `pause_next6` (Unix-Zeit) und beide als Text in Anlagenzeit (`pause_until_txt`, `pause_next6_txt`, etwa „Di 22.12. 06:00").
* **Internetabrufe laufen getrennt von der Steuerung.** Preise, PV-Prognose und Wetter holt eine eigene Aufgabe; die lokale Steuerung (SoC-Grenzen, Zeitlimits, Fronius-Zyklus) wartet nie auf das Internet. Lässt sich diese Aufgabe beim Start nicht anlegen (zu wenig Speicher), werden die Abrufe **ausgesetzt** und nicht in der Steuerung nachgeholt. Die Steuerung läuft mit den vorhandenen Daten weiter. Der eingeschränkte Betrieb steht unter „Wer regelt gerade?" („Abrufe ausgesetzt"), in den Problemen des Energiemanagers und als `feeds_off` in `/api/em/who`. Jede Minute wird das Anlegen erneut versucht.
* **Leistung und Ziel werden über die Auftragsnummer nachgeführt.** Die Nachregelung einer laufenden Plan-Ladung gilt nur dem eigenen Auftrag. Hat inzwischen jemand anderes einen Ladeauftrag gegeben, bekommt der nichts davon. Nimmt die Deye-Steuerung die neuen Werte nicht an, werden sie beim nächsten Durchlauf (10 s) erneut angeboten.
* **Letzte Entscheidungen:** `GET /api/em/who` liefert, wer jeden Akku gerade regelt, und die letzten 48 Zustandswechsel mit Uhrzeit, Quelle und Grund (im Arbeitsspeicher, seit dem Neustart).
* **Fakten je Speicher unter „Wer regelt gerade?":** Unter der Zeile jedes Akkus stehen auf der Webseite zusammen: das **Zielgerät** (Deye: Steuerbus und Adresse, dazu das Gerät eines noch offenen Eingriffs, wenn es ein anderes ist; BYD: IP, Port, Unit und Seriennummer des Fronius, bei einem Gerätetausch beide Seriennummern), der **letzte gültige Ladestand mit Alter** (nur 0–100 %; „kein gültiger Wert seit dem Start" sonst), **angefordert gegen bestätigt** (Richtung und Leistung, mit Alter der Rückmeldung) und der **Grund einer offenen Rücknahme** (Deye: Normal unbestätigt, Steuerziel verstellt, Normal nicht geschrieben, Einstellungsspeicher nicht lesbar; BYD: Rücknahme fällig, fehlgeschlagen, früheres Gerät, anderes Gerät an der Adresse). Die eine Zeile am Display bleibt kurz. In der API stehen sie als `deye_facts` und `byd_facts`: `dev`, `soc` (null = keiner), `soc_age` (s), `req`/`conf` (0 nichts, 1 Laden, 2 Entladen, 3 Entladesperre des BYD), `req_w`, `conf_w` (−1 = keine Rückmeldung), `conf_age` (s), `confirmed`, `undo` (0 nichts offen, 1 Normal unbestätigt, 2 Steuerziel verstellt, 3 Normal nicht geschrieben, 4 Speicher nicht lesbar, 5 BYD-Rücknahme fällig, 6 fehlgeschlagen, 7 früheres Gerät, 8 anderes Gerät an der Adresse) und `undo_txt`.
* **Drei Meldungen für Home Assistant:** „Rücknahme offen", „Regelzähler veraltet" und „Sperre ohne Wirkung" als Binärsensoren (`alert_undo`, `alert_meter`, `alert_lock` im Zustand `<basis>/em`). Sie schalten bei Beginn ein und bei Entwarnung aus. Dazu kommt „Deye-Akku gegen den Auftrag" (`alert_dir`), siehe [Deye-Steuerung](Deye-Steuerung). Dieselbe Prüfung gibt es für den **BYD** (`alert_dir_byd`): Hat der Fronius ein Zwangsladen oder -entladen bestätigt oder gilt unsere Entladesperre, und die gemessene Akkuleistung läuft 45 s lang in die Gegenrichtung (nach 60 s Einschwingzeit, Toleranz 150 W bzw. 5 % der PV-Leistung), steht hinter der BYD-Zeile „ACHTUNG: … lädt/entlädt der BYD mit … kW". Ohne frischen Messwert gilt die Wirkung als unbekannt. Beide Kennzeichen stehen in `/api/em/who`. „Rücknahme offen" gilt am Fronius auch dann, wenn er antwortet, das Zurückschreiben aber gescheitert ist.
* **Zwangsentladen braucht einen Ladestand:** Ein Entladen von der Webseite oder aus Home Assistant startet nur mit einem aktuellen, plausiblen SoC oberhalb der gewählten Untergrenze. Fehlt der SoC während des Entladens länger als 120 Sekunden, endet die Sitzung. Bei unterbrochener RS485-Verbindung ist die Abschaltung durch das Display nicht garantiert. Die Rücknahme bleibt dann sichtbar offen.
* **Fronius ohne Uhrzeit:** Auch bei einem Kaltstart ohne Zeitserver wird ein Eingriff, den ein früherer Lauf im Fronius hinterlassen hat, zurückgenommen. Wurde das Gerät inzwischen aus der Geräteliste entfernt, öffnet die Firmware dafür eine eigene Verbindung zur alten Adresse. Lassen sich die Originalwerte nicht speichern, wird kein neuer Eingriff geschrieben.

## Akkus sperren (Deye und BYD)

In der Statuskarte des Tabs „Energiemanagement“ stehen beide Akkus untereinander unter **„Akkus sperren“**: Zustand, Dauer (bis aufgehoben oder 1, 2, 4, 8, 12 Stunden), „Sperren“ und „Freigeben“. Gesperrt gibt ein Akku nichts ab, lädt aber weiter aus PV-Überschuss, etwa damit beim Laden des Autos kein Hausakku ins Auto wandert.

| | Deye | BYD |
| --- | --- | --- |
| Wie | Zähler-Emulation („Halten“), keine Register | Entladesperre am Fronius (OutWRte 0 %), zurückgelesen |
| Fällt das Display aus | nach 2 Minuten wieder frei | bleibt gesperrt (der Fronius hat keine Rückfallzeit) bis das Display wieder läuft oder im Fronius aufgehoben wird |
| Voraussetzung | – | „BYD-Steuerung erlaubt“ |

Gemeinsam für beide:

* **Angefordert, gesendet, gewirkt (Deye):** Die Deye-Sperre wirkt über die Zähler-Emulation. Dafür braucht es einen frischen Netzmesswert, einen aktuellen Ausgangswert des Deye und einen Deye, der unseren Zähler-Bus abfragt. `held` in `/api/em/plan` hieß immer nur „der Sperrtimer läuft“. Daneben stehen jetzt: `req` (Sperre oder „Halten“ angefordert), `sent` (die letzte Zähler-Antwort an den Deye, höchstens 10 s alt, enthielt die Korrektur), `why` (Klartext, warum nichts gesendet wird: kein Bus im Zähler-Modus, der Deye fragt nicht ab, kein frischer Netzmesswert, kein aktueller Ausgangswert), `effect` (am Akku-Register gemessen: 0 unbekannt, 1 entlädt nicht, 2 entlädt noch innerhalb der Toleranz, 3 entlädt weiter), `warn` (= 3: der Akku entlädt trotz Sperre seit mehr als 90 s mit über 150 W) und `dis_s` (seit wie vielen Sekunden). Für eine Wallbox-Automation ist `sent` + `effect` die Auskunft, die zählt; `warn` steht auch als Warnung im Log.
* **Unabhängig vom Energiemanager:** Jede Sperre ist eine eigene Anforderung neben dessen „Halten“ bzw. BYD-Sperre. Der Energiemanager hebt sie nicht auf, und umgekehrt.
* **Zeit:** Die Sperrzeit hält der ESP selbst. Beide Sperren stehen im NVS und überstehen Neustart und Update. Eine befristete Sperre endet nach Ablauf von selbst, beim BYD mit den vorherigen Werten (zurückgelesen).
* **Home Assistant:** Schalter „Deye-Akku sperren“ und „BYD-Akku sperren“ (`<basis>/em/deye_lock/set`, `…/byd_lock/set`, `1`/`0`, gilt bis aufgehoben) und je ein Sensor „… gesperrt bis“. *Retained* Befehle werden ignoriert. Für die Wallbox: eine Automation schaltet beide mit dem Ladezustand des Autos.

## Eine Verbindung je Fronius

Livewerte (PV, BYD-Leistung, SoC) und die Akkusteuerung (Sperre, Ladegrenze, Zwangsbetrieb, Regler) laufen über **dieselbe** Modbus-TCP-Verbindung. Die Zählerabfrage hält sie dauerhaft offen. Für einen Lese- oder Schreibvorgang leiht sich die Akkusteuerung diese Verbindung kurz aus, die Abfrage dieser Adresse wartet so lange. Bricht dabei eine Antwort ab, wird die Verbindung neu aufgebaut, damit keine verspätete Antwort in die nächste Abfrage gerät.

Früher öffnete die Akkusteuerung für jeden Vorgang eine zweite, kurze Verbindung. Wenn die 16 Sockets des Displays gerade knapp waren, schlug genau dieser Verbindungsaufbau fehl, und die Karte meldete „Keine Verbindung“, obwohl die Livewerte weiterliefen.

## Fronius-Werte von Hand, obere Ladegrenze

In der Karte „Fronius / BYD“ stehen neben **Reserve (MinRsvPct)**, **Entladen (OutWRte)** und **Laden (InWRte)** Schieberegler, 0–100 %. Bei den Raten steht die Leistung in W daneben. Geschrieben wird beim Loslassen und danach zurückgelesen. Das geht nur mit „BYD-Steuerung erlaubt“.

* **Grundwert während einer Sperre:** Hält der ESP gerade selbst ein Register (Entladesperre, Ladegrenze, Zwangsbetrieb), stellt der Regler den **Grundwert** ein, also den Wert, der nach dem Ende zurückkommt. Das Register selbst bleibt so lange, wie der ESP es braucht. Die Zeile zeigt beides, z. B. „26,04 % (2.000 W) · jetzt 0,00 % (Sperre)“. Der Grundwert liegt im NVS und übersteht einen Neustart.
* **Negative Raten** (also Zwangsbetrieb) gibt es nur über „Zwangsbetrieb“, nicht über die Regler.

**Obere Ladegrenze:** Modell 124 kennt keinen maximalen Ladestand, nur die Reserve nach unten. Die Grenze hält deshalb der ESP.

* Erreicht der BYD den eingestellten Wert, setzt er InWRte auf 0 % (Laden aus); 2 Prozentpunkte darunter gibt er wieder frei.
* Einstellbar 50–100 %, 100 % = aus. Der Wert wird in den Einstellungen gespeichert (`byd_max`).
* Mit der Entladesperre zusammen sind beide Richtungen gesperrt.
* Die Grenze gilt **immer**, auch für Zwangsladen. Liegt dessen Ziel höher, endet es an der Grenze („Ladegrenze erreicht“).
* Einstellbar auch in der Statuskarte unter „Ladegrenze“ (aus, 95 … 50 %).
* Wie bei der Sperre gilt: Fällt das Display dauerhaft aus, bleibt das Laden gesperrt, bis es im Fronius freigegeben wird.

## Zwangsbetrieb (Deye und BYD)

In der Statuskarte des Tabs „Energiemanagement“ steht unter **„Zwangsbetrieb“** je Akku eine Zeile: Richtung (Laden/Entladen), Leistung, Dauer (1–720 min), Ziel-Ladestand, „Starten“ und „Beenden“, darunter der Zustand. Geladen wird auch aus dem Netz. Der Zwangsbetrieb endet nach der Dauer oder beim Ziel-Ladestand, was zuerst kommt, und mit jedem Neustart des Displays. Der Energiemanager hält sich so lange heraus.

**Deye:**

* Läuft über dieselbe Steuerung wie das Laden des Energiemanagers (Register 142/143 bzw. 126–128): 250–20.000 W.
* Die Dauer zählt das **Display** (der Timer läuft auf dem ESP, nicht im Wechselrichter). Nach Ablauf schreibt das Display „Normal" in den Deye. Ist das Display dann abgeschaltet oder vom Bus getrennt, schaltet der Wechselrichter **nicht** von selbst zurück: der Zwangsbetrieb bleibt in seinen Registern stehen, bis das Display wieder läuft (es nimmt ihn beim Start zurück) oder jemand ihn am Wechselrichter beendet.
* Die einzige Grenze, die ohne Display gilt, ist beim **Laden** der Ziel-Ladestand: Er steht in den Zeitfenster-Registern des Deye, dort hört der Wechselrichter von selbst auf zu laden.
* Beim Entladen gibt es dafür kein Register; den Ladestand überwacht das Display.
* Wird die Betriebsart am Display oder per Home Assistant geändert, endet der Zwangsbetrieb ohne Rückschreiben.

**BYD:** Laden auch aus dem Netz (ChaGriSet = 1). Das braucht „BYD-Steuerung erlaubt“.

* **Register:** beide Grenzen in % von WChaMax, mit gleichem Betrag und entgegengesetztem Vorzeichen. Laden = InWRte +P, OutWRte −P. Entladen = OutWRte +P, InWRte −P. StorCtl_Mod 3. Die Akkuleistung muss zwischen −InWRte und +OutWRte liegen; mit einer negativen Grenze bleibt genau P übrig. Quelle sind Community-Beschreibungen ([libe.net](https://libe.net/en/byd-modbus), [loxforum](https://www.loxforum.com/forum/faqs-tutorials-howto-s-aa/132379-fronius-hybrid-with-modbus-tcp)), kein Fronius-Dokument. Jeder Schreibvorgang wird zurückgelesen.
* **Reihenfolge:** Erst die Grenze, die sich öffnet; sie wird zurückgelesen, bevor die schließende geschrieben wird. Dann die Freigabebits. So entsteht nie ein leerer Leistungsbereich, auch wenn der Fronius einen Wert ignoriert.
* **Ende:** nach der Dauer (1–720 min, Vorgabe 60) oder beim Ziel-Ladestand (Laden ≥, Entladen ≤), was zuerst kommt. Der ESP wacht selbst darüber, weil der Fronius keine Rückfallzeit hat. Ein Neustart des Displays beendet den Zwangsbetrieb ebenfalls: Die Originalwerte, InWRte eingeschlossen, kommen aus dem NVS zurück. Wird „BYD-Steuerung erlaubt“ ausgeschaltet, endet er sofort.
* **Vorrang:** Der Zwangsbetrieb geht vor die Sperre des Energiemanagers. Endet er, gilt wieder die Sperre (falls der Plan sie will) oder die Einstellung des Fronius.
* **Rollback:** Solange InWRte nicht zurückgeschrieben ist, lehnt `/ota/rollback` ab. Eine ältere Firmware würde die Sperrbits zurücksetzen, InWRte aber stehen lassen.

> [!WARNING]
> Der Zwangsbetrieb ist am Gerät noch nicht erprobt. Den ersten Lauf bitte mit kleiner Leistung und kurzer Dauer machen und dabei Fronius-App bzw. Solar.web beobachten. Zu prüfen ist, ob der Fronius die negativen Grenzen annimmt und wirklich mit P lädt oder entlädt.

## Einstellungen

| Feld | Vorgabe | Bereich |
| --- | --- | --- |
| Standort | — | Breite ±90°, Länge ±180° |
| PV-Felder | — | bis 6; 0,1…100 kWp, Neigung 0…90°, Ausrichtung 0…359°, AC-Grenze 0 (keine)…60 kW |
| Deye / BYD Kapazität | — | 0…500 kWh (ohne Deye-Kapazität kein Plan) |
| BYD-Reserve | 0 % | 0…100 % |
| Ladeleistung | 3 kW | 0,25…20 kW — ab ~2,5 kW lädt der Deye mit ~95 % |
| Mindestvorteil | 3 ct/kWh | 0…100 |
| Verschleiß | 2 ct/kWh | 0…100 |
| SoC min / max | 15 / 95 % | max mindestens 10 Punkte über min |
| Preisprognose (EPEX Predictor) | an | an/aus |
| Aufschlag für Prognosepreise | 3 ct/kWh | 0…50 |
| Höchstpreis Netzladen | 0 (keiner) | 0…200 ct/kWh |
| BYD zuerst aus dem Netz laden | aus | an/aus; braucht „BYD-Entladung sperren erlaubt“ und die Automatik |
| Ladeleistung BYD aus dem Netz | 2000 W | 100…10000 W |
| Preis / Zyklen je Akku | nicht gesetzt | 0…1 000 000 € / 0…50 000. Verschleiß je kWh = Preis ÷ (Kapazität × Zyklen); beim Deye ersetzt er den Verschleiß im Planer, beim BYD nur Anzeige |

Gespeichert im NVS (Namensraum `em`, Schlüssel `cfg`) und in der Einstellungssicherung. Lastprofil (`em/load`) und PV-Korrekturfaktoren (`em/pvcal`) sind gelernter Zustand und nicht Teil der Sicherung; das Lastprofil wird nicht geschrieben, solange das NVS fast voll ist.

## REST-API

| Methode | Adresse | Inhalt |
| --- | --- | --- |
| `GET` | `/api/em/cfg` | Einstellungen, PV-Felder als `planes[]{name,kwp,tilt,az,meter,ac,mid}` (`ac` in kW, 0 = keine Grenze; `mid` = Kennung des Messgeräts wie `id` in `/api/meter`, hat beim `POST` Vorrang vor dem Listenplatz `meter`; `mid` mit `meter` −1 = Gerät fehlt in der Liste); Token nur als `"tok":0/1`, ENTSO-E-Schlüssel nur als `"en":0/1`; dazu `epex` (0/1), `fc_margin` (ct), `max_chg` (ct, 0 = keine Grenze), `byd_grid` (0/1), `byd_grid_w` (W) |
| `POST` | `/api/em/cfg` | JSON mit denselben Feldern; `"token"` (Tibber) und `"entsoe"` (ENTSO-E-Schlüssel): fehlt = behalten, `""` = löschen. Alle Felder einschließlich Token und Schlüssel werden zuerst geprüft und dann gemeinsam gespeichert; bei einer Ablehnung ändert sich nichts |
| `GET` | `/api/em/prices` | `src` (`tibber`, `entsoe`, `energy-charts`, `epex`), `fetched`, `err`, `tomorrow`, `t0`, `step`, `known` (Slots ab `t0` mit echten Preisen, danach Prognose), `fc_fetched`, `total[]`, `energy[]` (ct/kWh), `mix{t0,step,ren[],solar[],wind_on[],wind_off[],wind_gw[],solar_gw[]}`, `sources[]` je Quelle: `name`, `host`, `used`, `last_try`, `last_ok`, `next`, `fails`, `r429`, `tomorrow`, `stage`, `err` |
| `GET` | `/api/em/forecast` | `total[]` kW, `meas_t0`, `planes[]{name,cal,kwh_today,kwh_tomorrow,meas_kwh_today,kw[],mkwh[],mcov[]}` — `mkwh` gemessene kWh je Viertelstunde ab `meas_t0` (null = keine Messung), `mcov` Abdeckung in % |
| `GET` | `/api/em/load` | `wd[96]`, `we[96]` kW (das Profil, mit dem geplant wird), `src[2]` (1 = Durchschnitt aus dem Langzeitspeicher), `avg_days[2]`, `hist_ok`, `hist_days`, `hist_from`, `today[96]` (heute gemessen), `days_wd`, `days_we` (gleitendes Mittel) |
| `GET` | `/api/em/hist?from=<unix>&n=<slots>` | Verlauf je Viertelstunde ab `from` (ohne: ab Mitternacht, bis jetzt; höchstens 576): `t0`, `step`, `found`, `total`, `oldest`, `act[]` (0 Normal, 1 Halten, 2 Laden), `flags[]` (Bit 0 Plan aktiv, Bit 1 pausiert, ab Bit 4 Betriebsart), `cov[]` (gemessene Sekunden von 900), `src[]` (Quelle des Deye-Auftrags: 1 niemand, 2 Display, 3 MQTT, 4 Web, 5 Preisschwelle, 6 Plan, 7 Leistungsdurchlauf, 8 System), `conf[]` (1 bestätigt, 2 ausstehend, 3 fehlgeschlagen), `soc[]`, `byd[]` in %, `bat[]`, `grid[]`, `pv[]`, `house[]` in W, `price[]` in ct; aus dem zweiten Eintrag `byd_src[]` (BYD-Auftrag: 1 niemand, 2 Plan, 3 Preisschwelle, 4 Web, 5 MQTT, 6 Display, 7 Sperre von Hand, 8 Rücknahme, 9 unbenannt), `byd_conf[]` (wie `conf[]`, 0 = keine Angabe), `byd_kind[]` (0 nichts, 1 Entladesperre, 2 Laden, 3 Entladen), `cov_grid[]`, `cov_pv[]`, `cov_house[]`, `cov_bat[]` (gemessene Sekunden je Größe), `imp_wh[]`, `exp_wh[]` (Netzbezug/-einspeisung in Wh über die Messzeit des Netzes); `null` = nicht aufgezeichnet. Jeder noch gespeicherte Zeitraum ist abrufbar, auch eine einzelne Viertelstunde von vor Monaten |
| `GET` | `/api/em/hist.csv?days=<n>` oder `?from=<unix>&to=<unix>` | Verlauf als CSV-Download (`deye-verlauf.csv`), in Stücken gesendet. `days` = lokale Tage zurück einschließlich heute (ohne Angabe 7, `0` = alles Gespeicherte); `to` ist ausschließend. Eine Zeile je Viertelstunde, auch für Lücken (`aufgezeichnet` = 0, Felder leer). Spalten: `zeit_lokal`, `utc_offset`, `unix`, `aufgezeichnet`, `preis_ct`, `plan` (normal/halten/laden), `plan_aktiv` (bis Build 433 `ausgefuehrt`; heißt: Plan war aktiv, nicht: vom Wechselrichter bestätigt), `pausiert`, `betriebsart` (aus/nur_planen/automatik), `deye_soc`, `byd_soc` (%, Ende der Viertelstunde), `deye_akku_w` (+ = Entladen), `netz_w` (+ = Bezug), `pv_w`, `haus_w` (Mittelwerte), `auftrag_quelle` (niemand/display/mqtt/web/preisschwelle/plan/leistungsdurchlauf/system), `auftrag_bestaetigt` (bestaetigt/ausstehend/fehlgeschlagen), `abdeckung_s` (gemessene Sekunden von 900); diese drei sind bei älteren Einträgen leer. Dahinter aus dem zweiten Eintrag: `byd_auftrag_quelle` (niemand/plan/preisschwelle/web/mqtt/display/sperre_von_hand/ruecknahme/unbenannt), `byd_auftrag_bestaetigt` (bestaetigt/ausstehend/fehlgeschlagen, leer ohne Auftrag), `byd_auftrag_art` (sperre/laden/entladen), `messzeit_netz_s`, `messzeit_pv_s`, `messzeit_haus_s`, `messzeit_deye_akku_s`, `netz_bezug_wh`, `netz_einspeisung_wh`. Viertelstunden ohne zweiten Eintrag: `nicht_aufgezeichnet` in den beiden ersten BYD-Spalten, der Rest leer. Neue Spalten kommen nur hinten dazu. Komma als Trenner, Dezimalpunkt |
| `GET` | `/api/em/savings` | Ersparnis je lokalem Tag (älteste zuerst, höchstens 32): `days[]{t0,slots,slots_exp,slots_due,soc_gap,cost,base,stored,imp,exp,pv,house,cov_s,slots_part,slots_skip,slots_nocov,slots_noprice}` in ct und kWh — `cov_s` Sekunden, die in die Summen eingingen (gegen `slots_due` × 900), `slots_part` nur mit der gemessenen Zeit gerechnet, `slots_skip` wegen zu wenig Messzeit ausgelassen, `slots_nocov` ältere Einträge ohne Angabe (voll gezählt), `slots_noprice` aufgezeichnet, aber ohne bekannten Preis (in keiner Summe); `slots` gezählte von `slots_exp` erwarteten Viertelstunden (92/96/100 je nach Zeitumstellung), `slots_due` davon schon abgelaufen (nur heute kleiner), `soc_gap` = 1: Ladestand an der Tagesgrenze fehlt. Dazu je Tag `imp_ct`, `rev_ct` (Bezugskosten, Einspeiseerlös über die Messzeit des Netzes), `slots_split` (Viertelstunden mit getrennt gezähltem Bezug/Einspeisung), `cov_grid_s`, `cov_pv_s`, `cov_house_s`, `fest` (1 = beim Tagesabschluss gespeichertes Ergebnis), `fest_seit` (Unix-Zeit), `mit{deye_ct,byd_ct,feedin_ct,feedin_neg0}` (womit der Tag bewertet ist: bei `fest` die Werte von damals) und bei `fest` zusätzlich `neu{cost,base,stored}` (derselbe Tag mit den Werten von jetzt, nur zum Vergleich). `estimate` = 1, `basis{deye_ct,byd_ct,feedin_ct,feedin_neg0}`: womit die Tage **ohne** `fest` bewertet sind (Werte von jetzt) |
| `GET` | `/api/em/loadhist?off=0&n=14` | gespeicherte Tage, neueste zuerst (höchstens 31 je Abruf): `total`, `days[]{date,wd,kwh,w[96]}` mit `w` in W je Viertelstunde, `null` = nicht gemessen |
| `GET` | `/api/em/plan` | `mode`, `act[]` (0 Normal, 1 Halten, 2 Laden), `kw[]`, `soc[]`, `grid[]`, `price[]`, `for[]`, `cost_plan`, `cost_base` (ct), `now{act,why,price,ren,solar,wind}`, `saving`, `pv_today`, `pv_tomorrow`, `deye_soc`, `next_charge[from,to]`, `bydc[]` (1 = BYD lädt aus dem Netz), `fc_from` (erste Viertelstunde mit Prognosepreis, unix, 0 = keine), `steps`, `cut` (Rechenbudget erreicht), `byd_grid{on,now,ours,from,to,need}`, `byd{ok,soc,blocked,no_revert,forcing,force,cap,cap_on,err}` |
| `GET` | `/api/em/fronius` | Model-124-Werte des Fronius, `blocked`, `no_revert`, `owed`, Zwangsbetrieb: `forcing` (übernommen), `force` (0 aus, 1 laden, 2 entladen), `force_w`, `force_until`, `force_soc`, `force_end`, obere Ladegrenze `cap` (100 = aus), `cap_on`, Grundwerte `base_known`, `base_out`, `base_in` (%) |
| `POST` | `/api/em/mode?m=0\|1\|2` | Aus / Nur planen / Automatik |
| `POST` | `/api/em/deye?cmd=charge\|discharge&w=…&min=…&soc=…` · `cmd=stop` | Zwangsbetrieb Deye: `w` 250–20000 W, `min` 1–720 (Vorgabe 60), `soc` 10–100 (Ende bei ≥ beim Laden, ≤ beim Entladen); Zustand in `/api/em/plan` unter `deye_force{mode,w,until,soc,active,end}` |
| `POST` | `/api/em/thr?bat=deye\|byd&on=0\|1&ct=…&w=…&soc=…` | Laden unter Preis: `ct` Endpreis (−100…200, Komma oder Punkt), `w` Deye 250–20000 / BYD 100–10000 W, `soc` 10–100; fehlende Werte bleiben. Einstellungen in `/api/em/cfg` unter `thr{deye,byd}{on,ct,w,soc}`, Zustand in `/api/em/plan` unter `thr{deye,byd}{active,full}` |
| `POST` | `/api/em/lock?bat=deye\|byd&on=1&min=…` · `on=0` | Akku sperren (`min` 0 oder fehlend = bis aufgehoben, sonst 1–1440) bzw. freigeben; Zustand in `/api/em/plan` unter `lock{deye{on,until,held,req,sent,effect,warn,dis_s,why},byd{on,until,held,allowed}}` (Deye-Felder siehe „Akkus sperren“) |
| `POST` | `/api/em/refresh?what=prices\|forecast\|plan\|all` | neu holen bzw. neu planen |
| `POST` | `/api/em/fronius?cmd=block&on=0\|1&min=…` · `cmd=reserve&pct=…` | BYD-Sperre wie `/api/em/lock?bat=byd`, Reserve setzen (nur mit „BYD-Steuerung erlaubt“) |
| `POST` | `/api/em/fronius?cmd=set&reg=reserve\|out\|in&v=…` | ein Wert von Hand, `v` in % (0–100); Antwort `msg: "gilt nach Ende der Sperre"`, wenn es der Grundwert war |
| `POST` | `/api/em/fronius?cmd=charge\|discharge&w=…&min=…&soc=…` · `cmd=stop` | BYD-Zwangsbetrieb: `w` 100–10000 W (höchstens WChaMax), `min` 1–720 (Vorgabe 60), `soc` Ende bei ≥ (laden, Vorgabe 100) bzw. ≤ (entladen, Vorgabe 20) |

Alle Reihen sind Viertelstunden ab `t0` (Unix-Zeit), `null` heißt unbekannt.

## MQTT und Home Assistant

Zusätzlich zu den bisherigen Werten veröffentlicht das Gerät unter `<basis>/energy` (alle 30 s) und meldet per Discovery:

* **Sensoren:** Strompreis (mit dem Preisverlauf als Attribut aus `<basis>/energy/prices`, für Diagrammkarten), Anteil Erneuerbare / Sonne / Wind, PV-Prognose heute / morgen, Plan jetzt (Normal/Halten/Laden), Plan-Begründung, Ersparnis laut Plan (€), nächstes Laden ab / bis, BYD-SoC, BYD-Entladung gesperrt, BYD-Zwangsbetrieb bis / zuletzt beendet.
* **Steuerung** (entfällt, wenn „Steuerung per MQTT“ aus ist): Energiemanager-Betriebsart, Netzladen-Leistung, Netzladen bis SoC, Mindestvorteil, BYD-Steuerung erlaubt, Knöpfe „Preise neu holen“ und „Neu planen“. Dazu Deye- und BYD-Zwangsbetrieb je als Auswahl (Aus/Laden/Entladen) mit den Zahlen Leistung, Dauer und „bis SoC“. Die Zahlen sind nur die Parameter, gestartet wird über die Auswahl. Ein *retained* Startbefehl wird ignoriert, sonst würde ihn der Broker bei jeder Neuverbindung erneut auslösen. Befehle gehen an `<basis>/em/<feld>/set`.

## BYD zuerst aus dem Netz laden

Der BYD ist die Reserve. Mit dem Schalter bekommt er vor dem Deye die **billigsten Viertelstunden der nächsten 24 h**, die er braucht, um seine obere Ladegrenze zu erreichen (ohne Grenze 100 %):

* Bedarf = (Ziel − SoC) × Kapazität ÷ √Wirkungsgrad, abzüglich des PV-Überschusses, den die Prognose in denselben 24 h erwartet;
* Viertelstunden = Bedarf ÷ (Ladeleistung × ¼ h), aufgerundet; nie eine über dem Höchstpreis;
* er beginnt erst, wenn der SoC 5 Punkte unter dem Ziel liegt, und lädt dann bis zum Ziel.

Ausgeführt wird das als Zwangsladung am Fronius (wie „Zwangsbetrieb“ unten) für den jeweiligen Block; der Fronius beendet sie selbst bei Ziel-SoC oder Blockende. Läuft ein Zwangsbetrieb von Hand, hält sich der Manager heraus. Der Deye plant unabhängig davon: Beide dürfen in derselben billigen Stunde laden. Im Diagramm zeigt ein magentafarbener Streifen die BYD-Ladezeiten.

## Laden unter Preis (je Akku)

In beiden Akku-Karten im Reiter „Energiemanagement“: **Laden unter … ct** mit eigener Leistung und eigenem Ziel-Ladestand, „An“/„Aus“. Solange der **Endpreis** der laufenden Viertelstunde unter der Schwelle liegt, lädt der Akku aus dem Netz, bis das Ziel erreicht ist. Das gilt **in jeder Betriebsart** (auch „Aus“ und „Nur planen“) und egal, was der Plan sagt. Beispiel Sommer: Der Plan braucht nichts, aber unter 0 ct (Geld fürs Beziehen) soll trotzdem geladen werden. Die Schwelle darf negativ sein.

* Am Ziel stoppt das Laden; es beginnt erst wieder, wenn der Ladestand 3 Punkte darunter liegt.
* Deye: über die Deye-Steuerung (Zielladestand im Wechselrichter), alle 30 min erneuert, endet ohne Erneuerung nach 1 h von selbst. Solange er lädt, lässt der Plan den Deye in Ruhe und, falls erlaubt, wird die Entladung des BYD gesperrt (sonst speiste der BYD in den Deye).
* BYD: als Zwangsladung am Fronius; braucht „BYD-Entladung sperren erlaubt“. Geht dem BYD-Netzladen des Plans vor.
* Ein Zwangsbetrieb von Hand (Karte, Display, MQTT) geht der Schwelle vor; ändert jemand den Deye, wartet die Schwelle bis zur nächsten Viertelstunde.
* Der Höchstpreis fürs Netzladen gilt hier nicht — die Schwelle ist die Grenze.

## Einmalige Reserve mit Termin

Mit „Einmalige Reserve mit Termin" im Reiter Energie legst du einmalig fest, dass der BYD zu einem Zeitpunkt mindestens einen bestimmten Ladestand haben soll, zum Beispiel morgen 07:00 Uhr mindestens 60 %. Der Energiemanager lädt dafür in den günstigsten Viertelstunden vor dem Termin aus dem Netz und entlädt den BYD bis dahin nicht unter das Ziel.

Schon beim Anlegen zeigt die Seite die vorgesehenen Ladezeiten, den erwarteten Netzbezug mit Kosten und den erreichbaren Ladestand. Liegen die günstigen Viertelstunden auseinander, steht jedes Ladefenster einzeln da.

Die Seite unterscheidet drei Dinge:

* **Gespeichert:** Ziel und Termin aus den Einstellungen. Das gilt in jeder Betriebsart, auch bei „Aus" und „Nur planen". Solange eine Reserve gespeichert ist, ist „Reserve löschen" sichtbar.
* **Berechnet:** erreichbar, nicht erreichbar, wartet auf Preise oder **derzeit nicht berechenbar**. Letzteres steht da, wenn Preise fehlen, der Ladestand oder die Kapazität des BYD unbekannt ist oder der Energiemanager aus ist. Ein früheres „erreichbar" bleibt dann nicht stehen.
* **Ausführung:** was die Automatik gerade tut: wartet auf das Ladefenster, lädt jetzt, sperrt das Entladen, ist pausiert. In „Nur planen" steht ausdrücklich da, dass nichts automatisch ausgeführt wird.

Die Reserve hängt nicht am Deye. Antwortet der Deye nicht oder fehlt seine Speichergröße, ist nur sein Plan leer („kein Plan: Deye antwortet nicht · BYD-Plan läuft weiter"). Reserve, BYD-Netzladen und die Entladesperre des BYD-Plans werden weiter berechnet; ein laufendes Ladefenster läuft weiter, die Sperre bleibt.

Der Höchstpreis fürs Netzladen, die Ladeleistung und die obere Ladegrenze des BYD bleiben verbindlich. Reicht die erlaubte Ladezeit nicht, meldet die Vorschau „nicht erreichbar" und nennt den Ladestand, der bis zum Termin möglich ist. Mindestvorteil und Verschleißkosten gelten für die Reserve nicht.

Liegt der Termin weiter in der Zukunft, als Preise bekannt sind, wartet die Reserve, bis die Preise bis zum Termin reichen. Der Termin darf höchstens sechs Tage voraus liegen.

Ausgeführt wird die Reserve nur in der Betriebsart **Automatik** und mit eingeschalteter BYD-Steuerung. Handbetrieb und Preisschwelle haben Vorrang. Nach dem Termin verfällt sie von selbst, in jeder Betriebsart, also auch bei „Aus". Sie gilt nur für den BYD.

Lehnt der Einstellungsspeicher das Löschen nach dem Termin ab, gilt die Reserve trotzdem nicht mehr: nichts wird mehr dafür geladen oder gesperrt. Die Seite zeigt dann **„Abgelaufen, Löschen ausstehend"**; das steht auch einmal im Entscheidungsprotokoll und in den Problemen des Energiemanagers. Das Löschen wird jede Minute wiederholt. Erst wenn das Speichern gelingt, steht „abgelaufen und entfernt" im Protokoll. Löscht oder ersetzt man die Reserve inzwischen selbst, ist nichts mehr offen. Früher wurde der Fehler übergangen und „entfernt" gemeldet, obwohl die Reserve noch gespeichert war.

Über die API: `POST /api/em/cfg` mit `rsv_on`, `rsv_soc` und `rsv_until` (Unix-Sekunden); der Stand steht unter `rsv` in `/api/em/who` und `/api/em/plan`:

| Feld | Bedeutung |
| --- | --- |
| `stored`, `soc`, `until`, `until_txt` | gespeichertes Ziel aus den Einstellungen (in jeder Betriebsart) |
| `state` | berechnet: 0 keine, 1 abgelaufen, 3 wartet auf Preise, 4 erreichbar, 5 nicht erreichbar, 2 und 6 derzeit nicht berechenbar (2: BYD-Werte fehlen, 6: keine Preise oder Manager aus) |
| `exec` | Ausführung: 0 keine Reserve, 1 Manager aus, 2 nur planen (nicht ausgeführt), 3 BYD-Steuerung aus, 4 pausiert, 5 wartet auf das Ladefenster, 6 lädt jetzt, 7 Entladen jetzt gesperrt, 8 Termin vorbei (in jeder Betriebsart) |
| `del_pending` | 1 = abgelaufen, Löschen ausstehend: der Speicher hat das Löschen abgelehnt, es wird jede Minute wiederholt |
| `mode` | Betriebsart des Energiemanagers (0 Aus, 1 Nur planen, 2 Automatik) |
| `soc_at`, `grid_kwh`, `cost_ct`, `slots` | Ergebnis der Berechnung (nur bei `state` 4 oder 5) |
| `nwin`, `win[]{from,to,from_txt,to_txt}` | die Ladefenster einzeln (höchstens vier aufgelistet, `nwin` zählt alle); `from`/`to` daneben bleiben die Spanne vom ersten bis zum letzten |

## Grenzen

* Ein Ladestand von 0 % ist ein Messwert (leerer Akku) und wird in Verlauf, Akkupreis und BYD-Planung so behandelt. „Unbekannt" ist nur ein fehlender Wert.
* **Nur 0 bis 100 % ist ein Ladestand.** Liefert ein Register etwas anderes (101 %, 65535 für „nicht vorhanden", beim Fronius 655,35 %), gilt der Ladestand als unbekannt: Der Plan wird dafür nicht auf „voll" gesetzt (früher auf 100 % gekappt), der Akkuinhalt in der Akkubewertung bleibt für diesen Schritt offen, die Preisschwelle startet und beendet nichts, die Reserve meldet „nicht berechenbar". Antwortet der Deye mit einem ungültigen Ladestand, steht „Ladestand des Deye ungültig" statt eines Deye-Plans; der BYD-Teil läuft weiter, und beim nächsten gültigen Wert wird sofort neu geplant. Eine laufende Plan-Ladung des Deye wird dann beim nächsten Neuplanen zurückgegeben, nicht auf Verdacht fortgesetzt.
* **Akkustrompreis auch negativ.** Wird bei negativem Netzpreis geladen, kostet der Inhalt weniger als nichts (leerer Akku, −5 ct, 90 % Wirkungsgrad: rund −5,6 ct je kWh im Akku). Gespeichert und beim Neustart geladen wird jeder Preis zwischen **−150 und +1000 ct/kWh** (−100 ct ist der tiefste Netzpreis, der als echt gilt; bei 70 % Wirkungsgrad wird daraus gut −140 ct). Die Rechnung hält ihr Ergebnis selbst in diesem Band. Jeder Akku wird beim Laden **für sich** geprüft: Ein unplausibler Wert setzt nur den Preis dieses Akkus zurück (er beginnt wieder bei der Einspeisevergütung); der andere Akku behält Preis, Netzanteil und Zähler. Bis Build 439 verwarf ein einziger negativer Preis beim Neustart den gemeinsamen Datensatz beider Akkus. **Zurück auf eine ältere Firmware:** Der Datensatz hat dasselbe Format; steht darin ein negativer Preis, verwirft die ältere Firmware wie bisher den ganzen Datensatz (beide Akkus beginnen bei der Einspeisevergütung, Zähler leer). Falsch gelesen wird nichts.
* Der BYD wird im Plan nicht modelliert — nur seine Entladung gesperrt, wenn der Deye lädt oder hält. Was er sonst tut, steckt im gemessenen Hausverbrauch.
* Einspeisevergütung ist mit 0 ct angesetzt.
* Flexible Verbraucher (Wallbox, Wärmepumpe, Heizstab) und Netzvorgaben (§ 14a, negative Preise abregeln) sind noch nicht eingebunden.
