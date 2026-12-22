# Einen vergangenen Tag mit anderen Einstellungen durchspielen

„Was hätte mich gestern eine höhere Reserve gekostet?“ — dieses Werkzeug rechnet das am Rechner aus. Es liest den Verlauf, den das Gerät als CSV ausgibt, nimmt einen Tag daraus als „so war es“ (Preise, PV, Hausverbrauch, Ladestand um Mitternacht) und lässt den **Planer der Firmware** mit ein oder zwei Sätzen von Einstellungen über diesen Tag laufen.

Das Gerät wird dabei nicht angesprochen und nichts an ihm verändert. Der Planer ist nicht nachgebaut: `replay.c` bindet `main/em_planner.c` selbst ein. Ändert sich der Planer, rechnet das Werkzeug nach dem nächsten `make` mit dem neuen.

## Bauen

Nötig sind nur ein C-Compiler und `make`.

```
make -C tools/replay          # erzeugt tools/replay/build/replay
make -C tools/replay test     # rechnet die erfundenen Tage in testdata/ nach
```

## Benutzen

1. **Verlauf herunterladen**, im Browser: `http://<gerät>/api/em/hist.csv?days=7` (oder auf der Seite `/deye` die Links „Verlauf als CSV-Datei: heute · 7 Tage · 31 Tage · alles“). Am besten so, dass der Tag **nach** dem gewünschten mit in der Datei ist — der Plan schaut voraus, und endet die Datei um Mitternacht, plant er am Abend ins Leere.
2. **Einstellungen aufschreiben**, wie sie am Gerät unter *Energie* stehen, in eine kleine Datei (Beispiel: `testdata/haus.ini`). Der Export enthält sie nicht.
3. **Durchspielen:**

```
tools/replay/build/replay --csv deye-verlauf.csv --tag 2026-12-20 \
    --basis haus.ini --a soc_min_pct=15 --b soc_min_pct=40 --stunden
```

`--basis` gilt für beide Varianten; `--a` und `--b` sagen, worin sich A und B davon unterscheiden — jeweils eine weitere Datei oder `schlüssel=wert`, beliebig oft. Ohne `--b` wird nur A gerechnet.

| Option | Bedeutung |
|---|---|
| `--csv DATEI` | der Verlauf-Export |
| `--tag JJJJ-MM-TT` | der lokale Tag, der durchgespielt wird (die Ortszeit steht in der Datei; die Zeitzone des Rechners spielt keine Rolle) |
| `--basis DATEI` | Einstellungen für beide Varianten |
| `--a …`, `--b …` | Abweichungen der Variante: Datei oder `schlüssel=wert` |
| `--horizont STD` | wie weit der Plan vorausschaut, 1–144 Stunden (Vorgabe 48), höchstens so weit die Datei reicht |
| `--start-soc PROZ` | Ladestand des Deye zu Tagesbeginn, statt des aufgezeichneten |
| `--preise-bekannt` | alle Preise gelten als echt, keiner als Prognose (siehe unten) |
| `--ohne-rest` | BYD und Übriges nicht aus den Messwerten herausrechnen (siehe unten) |
| `--luecken-max N` | so viele Viertelstunden ohne Messwert sind erlaubt (Vorgabe 8 = 2 Stunden) |
| `--stunden` | zusätzlich eine Tabelle Stunde für Stunde |
| `--zahlen` | nur die Ergebnisse als `schlüssel=wert`, für Skripte |

### Einstellungen

Die Schlüssel heißen wie die Felder der Firmware (`em_cfg_t`); der deutsche Name geht ebenso. Dezimalkomma oder -punkt. `#` beginnt einen Kommentar.

| Schlüssel | auch | Bedeutung | Vorgabe |
|---|---|---|---|
| `deye_kwh` | `kapazitaet_kwh` | nutzbare Kapazität des Deye-Akkus, kWh | **muss angegeben werden** |
| `soc_min_pct` | `reserve_pct` | Reserve: darunter wird nicht entladen, % | 15 |
| `soc_max_pct` | `max_soc_pct` | Netzladung höchstens bis hier, % | 95 |
| `charge_kw` | `ladeleistung_kw` | Netzladeleistung, kW | 3 |
| `min_spread_ct` | `spanne_ct` | Vorteil, den eine Ladung nach Verlusten mindestens bringen muss, ct/kWh | 3 |
| `cycle_cost_ct` | `verschleiss_ct` | Verschleiß je entladener kWh, ct | 2 |
| `inv_eur`, `cycles` | `akkupreis_eur`, `zyklen` | Kaufpreis und Vollzyklen des Deye-Akkus; sind beide gesetzt, ersetzt Preis ÷ (Kapazität × Zyklen) den Verschleiß von Hand — wie am Gerät | – |
| `feedin_ct` | `einspeisung_ct` | Einspeisevergütung, ct/kWh | 0 |
| `feedin_neg0` | `einspeisung_neg0` | 1 = keine Vergütung bei negativem Preis | 0 |
| `max_chg_ct` | `preisdeckel_ct` | keine Netzladung über diesem Preis; 0 = keine Grenze | 0 |
| `fc_margin_ct` | `prognose_aufschlag_ct` | zusätzlicher Vorteil für Züge, die einem Prognosepreis dienen, ct | 3 |
| `mode` | `betriebsart` | `automatik` = der Plan wird ausgeführt, `aus` = nur Eigenverbrauch | automatik |
| `pv_confidence` | `pv_vertrauen` | Anteil der PV, mit dem geplant wird | 0,8 (fest in der Firmware) |
| `dis_kw_max` | `entladeleistung_kw` | größte Entladeleistung, kW | 10 (fest in der Firmware) |
| `loss_dis_a/b/c`, `loss_chg_a/b/c` | `verlust_entladen_…`, `verlust_laden_…` | Verlustmodell a + b·P + c·P² in kW, wie es `/deye` als „Verlustmodell“ zeigt | Vorgabe des Planers |
| `idle_kw` | `leerlauf_kw` | Eigenverbrauch des Wechselrichters im Leerlauf, kW | 0,05 |

Das Gerät rechnet mit der an ihm **gemessenen** Verlustkurve, sobald genug Messwerte da sind. Wer genau nachrechnen will, trägt die drei Werte je Richtung von der Seite `/deye` ein; sonst gelten die Vorgabewerte des Planers.

## Was gerechnet wird

Für jede Viertelstunde des Tages, der Reihe nach:

1. Der Planer bekommt Preise, PV und Hausverbrauch von jetzt bis zum Horizont und den Ladestand des **simulierten** Akkus — und plant neu, wie das Gerät es jede Viertelstunde tut.
2. Die erste Viertelstunde dieses Plans (Normal, Halten oder Laden mit der geplanten Leistung) wird ausgeführt: mit dem Akku- und Verlustmodell des Planers, gegen die gemessene PV in voller Höhe.
3. Netzbezug, Einspeisung, Kosten und Erlös werden aufaddiert.

Ausgegeben werden je Variante: Netzbezug und Einspeisung in kWh, Kosten, Erlös, Ladestand am Tagesende und tiefster Stand, die aus dem Netz geladene Energie, die Zahl der Lade- und Halte-Viertelstunden, der kalkulatorische Verschleiß — und dieselbe Variante **ohne Plan** zum Vergleich. Darunter der **Unterschied B gegen A** und, soweit die Datei es hergibt, **was das Gerät an dem Tag wirklich tat** (aus `netz_w`, `deye_soc`, `plan`, `plan_aktiv`).

### Die Zeile „Gerät“

Die Zeile „Gerät“ zeigt, was das Gerät an dem Tag wirklich bezogen und eingespeist hat. Neuere Exporte (ab Build 439) enthalten dafür je Viertelstunde `netz_bezug_wh` und `netz_einspeisung_wh`: Das Gerät hat beide Richtungen getrennt gezählt. Dann rechnet das Werkzeug mit diesen Werten — Kosten = Bezug × Preis, Erlös = Einspeisung × Vergütung.

Ältere Exporte haben nur die mittlere Netzleistung je Viertelstunde (`netz_w`). Dann gilt Mittelwert × 15 min, und die Zeile ist mit **„<< NÄHERUNG“** markiert, samt Zahl der genäherten Viertelstunden. Die Näherung verliert jeden Wechsel innerhalb einer Viertelstunde: 7,5 min 2 kW Bezug und 7,5 min 2 kW Einspeisung ergeben im Mittel 0 W, wirklich waren es je 0,25 kWh — bei 30 ct Bezug und 8 ct Vergütung 5,5 ct Kosten statt 0. Ein Export vom Tag eines Updates kann beides enthalten; die Ausgabe nennt dann, wie viele Viertelstunden genähert sind.

Wo die Datei die Messzeiten enthält (`messzeit_netz_s`, `messzeit_haus_s`, sonst `abdeckung_s`), nennt die Ausgabe Viertelstunden, in denen das Netz weniger als 810 von 900 s gelesen wurde. Deren Zahlen sind zu klein und werden nicht hochgerechnet.

Enden die Varianten mit verschieden vollem Akku, wird der Unterschied zum mittleren Preis des Tages (Median) bewertet und gegengerechnet. Das ist eine grobe Bewertung: Was der Rest wert ist, entscheidet der Folgetag.

## Annahmen — was das Ergebnis sagt und was nicht

Das Werkzeug schreibt seine Annahmen bei jedem Lauf über das Ergebnis. Im Einzelnen:

* **Perfekte Prognose.** Geplant wird mit der *gemessenen* PV und dem *gemessenen* Hausverbrauch, als wären sie vorher bekannt gewesen. Die Prognosen, die das Gerät an jenem Tag hatte, stehen nicht im Export. Der Plan ist deshalb besser, als er am Gerät hätte sein können. Beide Varianten haben denselben Vorteil: **belastbar ist der Unterschied zwischen A und B**, nicht die einzelne Summe und nicht der Abstand zur Zeile „Gerät“.
* **Preise.** Der Planer verlangt für Züge, die einem Prognosepreis dienen, mehr Vorteil. Welche Preise damals schon echt waren, wird nachgebildet: vor 13 Uhr bis Mitternacht, danach bis zum Ende des Folgetags. Spätere Preise zählen als Prognose — allerdings mit den Werten, die später wirklich kamen. `--preise-bekannt` schaltet das ab.
* **Nur der Deye-Akku.** Der BYD wird nicht geplant. In der Vorgabe wird er so übernommen, wie er gemessen wurde: Was in einer Viertelstunde weder PV noch Deye noch Netz war (`haus_w − pv_w − deye_akku_w − netz_w`), gilt als fest, und der Deye deckt nur den Rest. Das setzt voraus, dass der BYD sich bei anderen Einstellungen gleich verhalten hätte. Mit `--ohne-rest` deckt der Deye den ganzen gemessenen Hausverbrauch. Ältere Einträge ohne Deye- und Netzwerte werden immer so gerechnet.
* **Nicht nachgebildet:** die Preisschwellen („laden unter X ct“), Handbetrieb und Pausen, die BYD-Sperre und BYD-Netzladung, die einmalige Reserve, abgelehnte oder verspätete Aufträge am Wechselrichter.
* **Modell statt Messung.** Akku und Verluste folgen dem Modell des Planers (Ladekurve über 90 %, Leerlauf, Verluste je Leistung). `deye_akku_w` ist die Leistung am Akku; die Wandlungsverluste des Deye stecken deshalb teils schon im bereinigten Hausverbrauch und werden leicht doppelt gezählt — in beiden Varianten gleich.
* **Messlücken.** Fehlt in einer Viertelstunde des Tages Preis, PV oder Hausverbrauch, gilt der letzte bekannte Wert, und die Ausgabe nennt die Zahl. Sind es mehr als `--luecken-max`, wird der Tag abgelehnt: Er taugt nicht für einen Vergleich. Eine Lücke *nach* dem Tag beendet dort die Vorschau des Plans.
* **Ende der Datei.** Reicht die Datei weniger als eine Stunde über eine Viertelstunde hinaus, plant das Gerät nichts und das Werkzeug auch nicht (Hinweis in der Ausgabe). Deshalb den Folgetag mit herunterladen.

## Die Testfälle

`make test` rechnet acht erfundene Tage (`testdata/*.csv`, keine echten Messwerte) und vergleicht mit `testdata/*.erwartet`. Dort steht die Rechnung von Hand als Kommentar.

| Fall | Was geprüft wird | Ergebnis |
|---|---|---|
| `flach` | 30 ct durchgehend, 1 kW Haus, Akku 10 kWh bei 50 %; Reserve 10 % gegen 40 % | keine Netzladung, kein Halten; A 21,36 kWh / 6,41 EUR, B 24,24 kWh / 7,27 EUR; B kostet 0,86 EUR mehr und hat 3 kWh mehr im Akku |
| `zweipreis` | 00–06 Uhr 10 ct, danach 40 ct, Akku leer; ohne Plan gegen mit Plan | geladen wird nur zu 10 ct: 8,53 kWh in 8 Viertelstunden; ohne Plan 8,19 EUR, mit Plan 5,97 EUR (−2,22 EUR) |
| `semikolon` | derselbe Tag mit Semikolon und Dezimalkomma | dieselben Zahlen |
| `luecken` | 12 Viertelstunden nicht aufgezeichnet | abgelehnt, Ende mit Fehler |
| `gemessen` | Zeile „Gerät“ (älterer Export, genähert) und der herausgerechnete BYD | gemessen 12,00 kWh / 3,60 EUR, 4,80 kWh von woanders; gerechnet 16,59 kWh / 4,98 EUR |
| `wechsel` | 12:00–12:15 je 7,5 min 2 kW Bezug und 2 kW Einspeisung, neuer Export | „Gerät“: je 0,25 kWh, 7,5 ct Kosten, 2 ct Erlös, 5,5 ct Saldo; keine Näherung |
| `wechsel_alt` | derselbe Tag als älterer Export | „Gerät“: 0,00 kWh, als NÄHERUNG markiert (alle 96 Viertelstunden) |
| `gemischt` | Export vom Tag eines Updates: bis 12 Uhr ohne Wh-Spalten, dazu Lücken und kurze Messzeiten | 17,10 kWh Bezug, 2,00 kWh Einspeisung, 4,97 EUR; genäherte, unvollständige und fehlende Viertelstunden einzeln genannt |

## Was im Export fehlt

Damit aus dem idealisierten Vergleich eine faire Nachrechnung wird („die Morgenplanung darf das Wetter vom Nachmittag nicht kennen“), müsste das Gerät zusätzlich festhalten, was es zum Zeitpunkt der Entscheidung wusste: die PV- und Verbrauchsprognose, bis wohin die Preise echt waren, und die Einstellungen samt Verlustmodell. Der Eintrag je Viertelstunde (32 Byte) ist voll; das braucht eigenen Speicherplatz und ist noch nicht umgesetzt.
