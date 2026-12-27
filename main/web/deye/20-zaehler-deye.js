
/* ---------------- Zaehler & Deye (Tab 1) ----------------
 * Gekapselt, damit sich nichts mit dem Register-Werkzeug darunter beisst --
 * das arbeitet bewusst mit globalen Funktionen fuer seine inline-onclicks. */
(function () {
"use strict";

const MODES = [
  { v: 0, label: "aus (Messwert durchreichen)",   unit: "",  hint: "Phase wird unverändert weitergegeben." },
  { v: 1, label: "Offset  (+/- Watt addieren)",   unit: "W", hint: "gesendet = gemessen &minus; Sollwertanteil + Offset" },
  { v: 2, label: "Absolut (festen Wert senden)",  unit: "W", hint: "gesendet = fester Wert, Messwert wird ignoriert" },
  { v: 3, label: "Skalieren (Prozent)",           unit: "%", hint: "gesendet = (gemessen &minus; Sollwertanteil) × Prozent/100" }
];
const PH = ["L1", "L2", "L3"];

const $ = (id) => document.getElementById(id);
let dirty = false;          /* solange der Nutzer tippt, Felder nicht überschreiben */
let last = null;

function fmt(x, dec) {
  if (x === undefined || x === null || !isFinite(x)) return "–";
  const s = x.toFixed(dec === undefined ? 0 : dec);
  return /^-0(\.0+)?$/.test(s) ? s.slice(1) : s;   /* (-0.4).toFixed(0) ist "-0" */
}
/* Servertext (Geraetename, IP, Rolle) ist Nutzereingabe und kommt nur JSON-,
 * nicht HTML-escaped -- vor innerHTML immer hier durch. */
function esc(s) {
  return String(s == null ? "" : s).replace(/[&<>"']/g,
    c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}
function cls(w) { return w > 0.5 ? "pos" : (w < -0.5 ? "neg" : ""); }
/* data-l ist der Spaltenname fuer das Handy: dort verschwindet der Tabellen-
 * kopf und jede Zeile wird eine Karte, die Zelle traegt ihr Label selbst. */
function td(txt, klass, label) {
  return '<td' + (klass ? ' class="' + klass + '"' : '') +
         (label ? ' data-l="' + label + '"' : '') + '>' + txt + '</td>';
}

/* ---------- Manipulations-Formular (einmal aufbauen) ---------- */
function buildManipRows() {
  let h = "";
  for (let k = 0; k < 3; k++) {
    let opts = MODES.map(m => '<option value="' + m.v + '">' + m.label + '</option>').join("");
    h += '<tr>' +
         '<td><b>' + PH[k] + '</b></td>' +
         '<td class="c-mode" data-l="Modus"><select id="m' + k + '">' + opts + '</select></td>' +
         '<td class="c-val" data-l="Wert"><input type="number" id="v' + k + '" step="10" min="-30000" max="30000" value="0"> <span class="hint" id="u' + k + '"></span></td>' +
         '<td class="c-eff hint" id="h' + k + '"></td>' +
         '</tr>';
  }
  $("manipBody").innerHTML = h;
  for (let k = 0; k < 3; k++) {
    $("m" + k).addEventListener("change", () => { dirty = true; syncHints(); });
    $("v" + k).addEventListener("input",  () => { dirty = true; });
  }
  $("mEn").addEventListener("change", () => { dirty = true; });
  $("sp").addEventListener("input",   () => { dirty = true; });
  $("gSrc").addEventListener("change", switchSrc);
  $("trLevel").addEventListener("change", setTrace);
  syncHints();
}

/* Auswahl des Regelzaehlers: jedes Geraet mit der Rolle Netz-Zaehler (grid),
 * markiert ist das, auf das der Deye gerade regelt (act). Die Liste wird nur
 * neu gebaut, wenn sich die Zaehler aendern -- sonst klappte sie dem Nutzer
 * bei jedem Poll unter dem Finger zu. */
let srcSig = "", srcBusy = false;
function renderSrc(meters) {
  const sel = $("gSrc"), grid = meters.filter(g => g.grid), act = grid.find(g => g.act);
  $("gSrcSum").textContent = act ? act.name || act.mfr : "";
  const sig = grid.map(g => g.idx + ":" + g.act + ":" + g.conn + ":" + (g.name || g.mfr)).join("|");
  if (srcBusy || sig === srcSig || document.activeElement === sel) return;
  srcSig = sig;
  if (!grid.length) {
    sel.innerHTML = "<option>kein Netz-Zähler eingerichtet</option>";
    sel.disabled = true;
    $("gSrcMsg").textContent = "";
    return;
  }
  sel.innerHTML = grid.map(g => '<option value="' + g.idx + '"' + (g.act ? " selected" : "") + ">" +
    esc(g.name || g.mfr) + " (" + esc(g.mfr) + ", " + esc(g.ip) + " Unit " + g.slave + ")" +
    (g.conn ? "" : " – keine Verbindung") + "</option>").join("");
  sel.disabled = grid.length < 2;
  $("gSrcMsg").textContent = grid.length < 2
    ? "Zweiten Zähler unter „Modbus-TCP-Geräte“ mit der Rolle „Netz-Zähler“ anlegen (Fronius Smart Meter: IP des Symo, Unit 240)."
    : "";
}
async function switchSrc() {
  const sel = $("gSrc"), g = (last ? last.meters : []).find(x => x.idx === +sel.value);
  if (!g || g.act) return;
  const name = g.name || g.mfr;
  if (!confirm("Der Deye regelt dann auf \u201e" + name + "\u201c.\n\n" +
               "Beim Umschalten bekommt er für einen Moment 0 W, bis der neue " +
               "Zähler gelesen ist. Umschalten?")) { srcSig = ""; renderSrc(last.meters); return; }
  srcBusy = true; sel.disabled = true;
  $("gSrcMsg").textContent = "schalte um …";
  try {
    const r = await fetch("/api/meter/src?idx=" + g.idx, { method: "POST", cache: "no-store" });
    const d = await r.json();
    $("gSrcMsg").textContent = d.ok ? "Regelzähler: " + name : "Fehler: " + (d.err || "?");
  } catch (e) {
    $("gSrcMsg").textContent = "Fehler: keine Verbindung";
  }
  srcBusy = false; srcSig = "";
  setTimeout(() => { $("gSrcMsg").textContent = ""; srcSig = ""; }, 5000);
  poll();
}

/* ---------- Modbus-Mitschnitt (mb_trace) ---------- */
let trSig = "", trBusy = false;
function renderTrace(d) {
  const lvl = $("trLevel");
  if (!trBusy && document.activeElement !== lvl) lvl.value = d.level;
  const names = {};
  (last ? last.meters : []).forEach(g => { names[g.idx] = g.name || g.mfr; });
  const ids = Object.keys(names).map(Number).sort((a, b) => a - b);
  const sig = ids.map(i => i + ":" + names[i]).join("|") + "#" + d.mask;
  if (!trBusy && sig !== trSig) {
    trSig = sig;
    $("trDevs").innerHTML = '<span class="hint">Geräte:</span> ' + ids.map(i =>
      '<span class="sw"><input type="checkbox" class="trDev" id="trDev' + i + '" value="' + i + '"' +
      ((d.mask >> i) & 1 ? " checked" : "") + '> <label for="trDev' + i + '" style="font-size:13px;color:var(--fg);">' +
      esc(names[i]) + "</label></span>").join(" ");
    document.querySelectorAll(".trDev").forEach(c => c.addEventListener("change", setTrace));
  }
  let h = "", bad = 0;
  for (const s of d.since_boot) {
    bad += s.timeout + s.exc + s.conn_fail;
    h += "<tr><td style=\"text-align:left;\">" + esc(s.name || names[s.dev] || ("Gerät " + s.dev)) + "</td>" +
      td(s.req, "", "Anfragen") +
      td('<span class="' + (s.timeout ? "pos" : "") + '">' + s.timeout + "</span>", "", "Timeouts") +
      td(s.exc, "", "Exceptions") + td(s.slow, "", "langsam") +
      td(s.lat_avg, "", "Antwort Ø [ms]") + td(s.lat_max, "", "max [ms]") +
      td((s.gap_ok_max / 1000).toFixed(1), "", "längste Lücke [s]") +
      td(s.conn_ok + " / " + s.conn_fail, "", "Verbindungen") + "</tr>";
  }
  $("trBody").innerHTML = h || '<tr><td colspan="9" class="hint">noch keine Anfragen</td></tr>';
  const lv = { off: "MQTT aus", errors: "MQTT: Auffälliges", all: "MQTT: jede Anfrage" }[d.level] || "";
  $("trSum").textContent = lv + (d.sockets ? " · Sockets " + d.sockets.used + "/" + d.sockets.max : "");
  $("trSock").textContent = d.sockets ? "Sockets belegt: " + d.sockets.used + " von " + d.sockets.max + "." : "";
}
async function pollTrace() {
  try {
    const r = await fetch("/api/mbtrace?n=0", { cache: "no-store", signal: sig(4000) });
    renderTrace(await r.json());
  } catch (e) { /* naechster Durchlauf */ }
}
async function setTrace() {
  const devs = Array.from(document.querySelectorAll(".trDev")).filter(c => c.checked).map(c => c.value);
  let level = $("trLevel").value;
  if (!devs.length) level = "off";                 /* ohne Geraet gibt es nichts auszugeben */
  trBusy = true;
  $("trMsg").textContent = "…";
  try {
    const q = "level=" + level + (devs.length ? "&dev=" + devs.join(",") : "") + "&n=0";
    const r = await fetch("/api/mbtrace?" + q, { method: "POST", cache: "no-store" });
    const d = await r.json();
    $("trMsg").textContent = d.ok === false ? "Fehler: " + (d.err || "?") : "gespeichert";
    trBusy = false; trSig = "";
    if (d.ok !== false) renderTrace(d);
  } catch (e) {
    $("trMsg").textContent = "Fehler: keine Verbindung";
    trBusy = false;
  }
  setTimeout(() => { $("trMsg").textContent = ""; }, 4000);
}

function syncHints() {
  for (let k = 0; k < 3; k++) {
    const m = MODES[+$("m" + k).value] || MODES[0];
    $("u" + k).textContent = m.unit;
    $("h" + k).innerHTML   = m.hint;
    $("v" + k).disabled    = (m.v === 0);
  }
}

function formMatches(s, m) {
  if ($("mEn").checked !== !!m.en) return false;
  if (Math.round(+$("sp").value) !== Math.round(s.sp)) return false;
  for (let k = 0; k < 3; k++) {
    const ph = m.en ? m.ph[k] : { mode: 0, val: 0 };
    if (+$("m" + k).value !== ph.mode) return false;
    if (ph.mode && Math.abs(+$("v" + k).value - ph.val) > 0.05) return false;
  }
  return true;
}

function manipText(mode, val) {
  if (mode === 1) return (val >= 0 ? "+" : "") + fmt(val) + " W";
  if (mode === 2) return "= " + fmt(val) + " W";
  if (mode === 3) return "× " + fmt(val, 1) + " %";
  return "–";
}

/* ---------- Gerätetabelle: die Leistungszelle ----------
 * Was "Leistung" heißt, hängt von der Rolle ab (rc = mb_role_t): Zähler
 * liefern eine Netz-/Erzeugungsleistung, ein Wechselrichter seine
 * PV-Produktion (bei Fronius steht die in pv, nicht in w -- w ist dort die
 * Batterieleistung des Hybrid), eine Batterie Leistung + SoC.
 *
 * Zwei Fragen, zwei Kennzeichen:
 *   Messbarkeit   pv_ok / bat_ok / soc_ok: die Zahl daneben ist eine Messung
 *                 der letzten Runde. Sonst steht ein Strich da -- nicht "0 W"
 *                 oder "0 %", die wie ein Messwert aussehen.
 *   Ausstattung   bat_has: das Gerät HAT einen Akku. Nur danach richtet sich,
 *                 ob ein Wechselrichter eine Akku-Angabe bekommt.
 * Beides war vermischt: ein leerer, ruhender Hybridakku (0 W, 0 %, beides
 * gemessen) verlor seine Angabe, und ein reiner PV-Wechselrichter bekam eine
 * leere, weil seine zwei Akkufelder "nicht gemessen" sind.
 *
 * gone: das Gerät antwortet nicht mehr. Die drei Kennzeichen sind dann alle
 * falsch; für den letzten Stand (devPowerCell) zählt, was die letzte
 * BEANTWORTETE Runde gemessen hat: last, Bit 0 PV, 1 Akkuleistung, 2 SoC.
 * Fehlt ein Kennzeichen (ältere Firmware, andere Quelle), gilt das Feld als
 * gültig, und die Akku-Angabe richtet sich wie früher nach den Zahlen.
 * Ohne Seite prüfbar: nur fmt und cls werden gebraucht. */
function devPower(g, gone) {
  const W = (x) => fmt(x) + " W";
  const known = (k) => g[k] !== undefined && g[k] !== null;
  const ok = (k, bit) => gone ? (!known("last") || !!(g.last & bit))
                              : (!known(k) || !!g[k]);
  const pvOk = ok("pv_ok", 1), batOk = ok("bat_ok", 2), socOk = ok("soc_ok", 4);
  const akku = () => "Akku " + (batOk ? '<span class="' + cls(g.w) + '">' + W(g.w) + "</span>" : "–") +
                     " · " + (socOk ? fmt(g.soc) + " %" : "–");
  if (g.rc === 2) {                                  /* Wechselrichter */
    const hasBat = known("bat_has") ? !!g.bat_has : !!(g.w || g.soc);
    return (pvOk ? '<span class="neg">PV ' + W(g.pv) + "</span>" : "PV –") +
           (hasBat ? " · " + akku() : "");
  }
  if (g.rc === 3) return akku();                     /* Batterie */
  return '<span class="' + cls(g.ptot) + '">' + W(g.ptot) + "</span>";   /* Zähler */
}
/* Bei Verbindungsabbruch behält die Firmware den letzten gelesenen Wert --
 * den zeigen wir gedämpft, statt einen Strich: „weg" plus letzter Stand sagt
 * mehr als „weg" allein. Direkt nach einem Neustart gibt es noch keinen. */
function devPowerCell(g) {
  if (g.conn) return devPower(g, false);
  if (!g.pv && !g.w && !g.soc && !g.ptot && !g.last) return "–";
  return '<span class="hint">zuletzt: ' + devPower(g, true) + "</span>";
}

/* ---------- Anzeige ---------- */
function render(d, live) {
  last = d;
  const s = d.served, m = d.manip;

  /* Status-Pills */
  const stale = $("pStale");
  /* Drei Zustände statt zwei: frisch, Überbrückung mit 0 W, und stumm (der
     Zähler antwortet nicht mehr, der Deye regelt mit seinem eigenen CT). */
  if (s.fresh) {
    stale.textContent = "Zählerwert frisch";
  } else if (s.quiet) {
    stale.textContent = "Zähler STUMM seit " + (s.stale || 0) + " s → Deye nutzt seinen CT";
  } else if (s.hold) {
    stale.textContent = "Zählerwert VERALTET → 0 W (Überbrückung, stumm nach " + s.hold + " s)";
  } else {
    stale.textContent = "Zählerwert VERALTET → 0 W gesendet";
  }
  stale.className   = "pill " + (s.fresh ? "ok" : "bad");

  const sl = $("pSlave");
  sl.textContent = s.slave ? "Emulation aktiv" : "kein Bus im Slave-Modus";
  sl.className   = "pill " + (s.slave ? "ok" : "bad");

  const sp = $("pSplit");
  /* est: Phasenblock der letzten Messung fehlt -- die vorige Aufteilung wurde
   * auf die neue Summe verschoben. Die Summe stimmt, die Aufteilung ist geschaetzt. */
  sp.textContent = s.per_phase ? "echte Phasenwerte"
                 : s.est ? "Phasen geschätzt (vorige Aufteilung, neue Summe)"
                 : "Summe ÷ 3 (keine Phasendaten)";
  sp.className   = "pill " + (s.per_phase ? "ok" : s.est ? "hot" : "");

  const mp = $("pManip");
  mp.textContent = m.en ? "Manipulation AKTIV" : "Manipulation aus";
  mp.className   = "pill " + (m.en ? "hot" : "");
  $("manipSum").textContent = m.en ? "AKTIV" : "aus";

  renderSrc(d.meters);

  $("pInfo").textContent =
    s.req + " Anfragen vom Deye" +
    (s.req ? " · letzte vor " + (s.age / 1000).toFixed(1) + " s" : "") +
    /* Anfragen und Antworten getrennt: bewusstes Schweigen ist kein Busfehler. */
    (s.ans != null ? " · " + s.ans + " beantwortet" +
                     (s.skip ? ", " + s.skip + " bewusst ausgelassen" : "") : "") +
    (s.sent && s.sent.ok ? " · zuletzt gesendet " + Math.round(s.sent.total) + " W" +
                           (s.sent.fresh ? "" : " (Überbrückung)") : "");

  /* Phasentabelle */
  const spPhase = s.sp / 3;
  let h = "";
  for (let k = 0; k < 3; k++) {
    const meas = s.real[k], out = s.p[k];
    const mm = m.en ? m.ph[k] : { mode: 0, val: 0 };
    h += "<tr>" +
      "<td><b>" + PH[k] + "</b></td>" +
      td(fmt(s.per_phase && d.gridPh ? d.gridPh.v[k] : NaN, 1), "", "U [V]") +
      td(fmt(s.per_phase && d.gridPh ? d.gridPh.i[k] : NaN, 2), "", "I [A]") +
      td('<span class="' + cls(meas) + '">' + fmt(meas) + "</span>", "big", "gemessen [W]") +
      td(fmt(-spPhase), "", "Sollwert [W]") +
      td('<span class="' + (mm.mode ? "man" : "") + '">' + manipText(mm.mode, mm.val) + "</span>", "", "Manipulation") +
      td('<span class="' + cls(out) + '">' + fmt(out) + "</span>", "big", "an Deye [W]") +
      td(fmt(s.i[k], 2), "", "an Deye [A]") +
      "</tr>";
  }
  h += '<tr class="sum">' +
    "<td>Summe</td><td>–</td><td>–</td>" +
    td('<span class="' + cls(s.real_total) + '">' + fmt(s.real_total) + "</span>", "big", "gemessen [W]") +
    td(fmt(-s.sp), "", "Sollwert [W]") + td("") +
    td('<span class="' + cls(s.total) + '">' + fmt(s.total) + "</span>", "big", "an Deye [W]") +
    td("") + "</tr>";
  $("phaseBody").innerHTML = h;

  /* Formular nur befüllen, solange der Nutzer nichts angefasst hat. `dirty`
   * wurde bisher nur durch Senden geloescht: einmal ein Menue angefasst und
   * es sich anders ueberlegt, und das Formular folgte dem Geraet nie wieder.
   * Stimmt das Formular mit dem Geraet ueberein, ist nichts mehr "dirty". */
  if (dirty && formMatches(s, m)) dirty = false;
  if (!dirty) {
    $("mEn").checked = !!m.en;
    $("sp").value    = s.sp;
    for (let k = 0; k < 3; k++) {
      $("m" + k).value = m.ph[k].mode;
      $("v" + k).value = m.ph[k].val;
    }
    syncHints();
  }

  /* Gerätetabelle. Die Leistungszelle baut devPowerCell (oben). */
  let dh = "";
  for (const g of d.meters) {
    const p = g.phases ? g.p : null;
    dh += "<tr" + (g.conn ? "" : ' class="off"') + ">" +
      "<td>" + esc(g.name || g.mfr) +
        (g.act ? ' <span class="pill ok" title="Auf diesen Zähler regelt der Deye">regelt</span>' : "") +
        "</td>" +
      td(esc(g.ip) + ":" + g.slave, "", "IP") +
      td(g.conn ? '<span class="pill ok">ok</span>' : '<span class="pill bad">weg</span>', "c-st") +
      td(p ? '<span class="' + cls(p[0]) + '">' + fmt(p[0]) + "</span>" : "–", "", "L1 [W]") +
      td(p ? '<span class="' + cls(p[1]) + '">' + fmt(p[1]) + "</span>" : "–", "", "L2 [W]") +
      td(p ? '<span class="' + cls(p[2]) + '">' + fmt(p[2]) + "</span>" : "–", "", "L3 [W]") +
      td(devPowerCell(g), "c-pw", "Leistung") +
      td(g.phases ? (g.age / 1000).toFixed(1) + " s" : "–", "", "Phasen-Alter") +
      "</tr>";
  }
  /* Der Deye haengt nicht am Modbus-TCP, sondern am RTU-Master-Bus -- er
   * gehoert hier trotzdem hin: erst mit seinem AC-Ausgang je Phase ergibt die
   * Tabelle das vollstaendige Bild der Phasenverteilung im Haus. */
  if (live && live.valid) {
    const iv = live.inv, on = live.online && (live.blocks & BLK.out);
    dh += '<tr class="' + (on ? "" : "stale ") + (live.online ? "" : "off") + '">' +
      "<td>Deye (AC-Ausgang)</td>" +
      td("RS485 / RTU", "hint", "IP") +
      td(live.online ? '<span class="pill ok">ok</span>' : '<span class="pill bad">weg</span>', "c-st") +
      td(span(cls(iv.p[0]), fmt(iv.p[0])), "", "L1 [W]") +
      td(span(cls(iv.p[1]), fmt(iv.p[1])), "", "L2 [W]") +
      td(span(cls(iv.p[2]), fmt(iv.p[2])), "", "L3 [W]") +
      td(span(cls(iv.total), fmt(iv.total) + " W"), "c-pw", "Leistung") +
      td((live.age / 1000).toFixed(1) + " s", "", "Phasen-Alter") +
      "</tr>";
  }
  $("devBody").innerHTML = dh || '<tr><td colspan="8" class="hint">Kein Modbus-TCP-Gerät konfiguriert.</td></tr>';
}

/* ---------- Was der Deye selbst misst (/api/deye/live) ---------- */

/* Registerbloecke, die die Firmware getrennt liest: faellt einer aus, bleiben
 * seine Zahlen als letzter Stand stehen und werden hier gedimmt. */
const BLK = { bat: 1, grid: 2, out: 4, pv: 8 };

function fmtW(x)     { return fmt(x) + " W"; }
function span(k, t) { return k ? '<span class="' + k + '">' + t + "</span>" : t; }

function tile(id, fresh, val, klass, foot) {
  const e = $(id);
  e.classList.toggle("stale", !fresh);
  e.querySelector(".val").innerHTML  = span(klass, val);
  e.querySelector(".foot").innerHTML = foot || "";
}

/* Wirkungsgrad fuer die Kachel WR-Ausgang. Die DC-Seite ist Batterie PLUS PV:
 * scheint die Sonne, speist beides den Wechselrichter, und nur die Summe
 * steht seinem AC-Ausgang gegenueber. Vorzeichen wie in /api/deye/live:
 * bat.p + = entlaedt, inv.total - = liefert AC.
 *   jetzt  -- aus dieser Runde; unter 50 W ist das Rauschen, also "–"
 *   Ø      -- Energie seit Neustart, von der Firmware aufsummiert */
function effPct(out, inp) { return inp > 0 ? fmt(100 * out / inp, 1) + " %" : "–"; }
function kWh(wh)          { return fmt(wh / 1000, 2); }

/* "seit 2 h 13 min" -- wie lange die Statistik schon sammelt. */
function fmtSince(sec) {
  const d = Math.floor(sec / 86400), h = Math.floor(sec / 3600) % 24, m = Math.floor(sec / 60) % 60;
  return d ? d + " T " + h + " h" : (h ? h + " h " + m + " min" : m + " min");
}

/* Momentanwert fuer die Kachel Wirkungsgrad: { val, dir }, val "–" wenn
 * gerade nichts Sinnvolles zu messen ist. */
function effNow(l) {
  const e = l.eff;
  const fresh = (l.blocks & (BLK.bat | BLK.out | BLK.pv)) === (BLK.bat | BLK.out | BLK.pv);
  const dc = l.bat.p + l.pv.total, ac = -l.inv.total;
  /* Momentanwert nur, wenn die Firmware die Runde gezaehlt hat (e.ok): das
   * Batterieregister hinkt dem AC-Register bei jeder Laststufe Sekunden
   * hinterher, und dann stehen da 98 % oder 900 %. */
  if (fresh && (!e || e.ok)) {
    if (l.bat.p > 0 && dc >= 50)
      return { val: effPct(Math.max(ac, 0), dc),
               dir: "Batt" + (l.pv.total > 0.5 ? "+PV" : "") + "→AC" };
    if (l.bat.p < 0 && ac <= -50 && dc < 0)
      return { val: effPct(-dc, -ac), dir: "AC→Batt" };
  }
  return { val: "–", dir: "gerade nicht messbar" };
}

/* Statistik unter dem Momentanwert, eine Zeile je Richtung. */
function effStats(e) {
  if (!e) return "";   /* aeltere Firmware ohne Energiezaehler */
  /* Eine Richtung erst ab 10 Wh: ein paar Runden Rauschen beim Umschalten
   * ergaeben sonst "Ø 0.0 %". Was die Zahlen sind, steht nur am Rechner.
   * Entladen zaehlt seit dem letzten vollen Akku (Firmware setzt nach 60 min
   * auf 100 % zurueck) oder dem Knopf, Laden seit Neustart oder Knopf. */
  let s = "";
  if (e.dis_dc >= 10)
    s += "<br>Entladen Ø " + effPct(e.dis_ac, e.dis_dc) + " · "
       + kWh(e.dis_dc) + " → " + kWh(e.dis_ac) + " kWh · "
       + fmtSince(e.dis_since || 0) + (e.dis_full ? " seit voll" : "");
  if (e.chg_ac >= 10)
    s += "<br>Laden Ø " + effPct(e.chg_dc, e.chg_ac) + " · "
       + kWh(e.chg_ac) + " → " + kWh(e.chg_dc) + " kWh · " + fmtSince(e.since || 0);

  const lt = e.lt;
  if (lt && (lt.dis_dc >= 10 || lt.chg_ac >= 10)) {
    const p = [];
    if (lt.dis_dc >= 10) p.push("entl. " + effPct(lt.dis_ac, lt.dis_dc));
    if (lt.chg_ac >= 10) p.push("laden " + effPct(lt.chg_dc, lt.chg_ac));
    s += "<br>Langzeit Ø " + p.join(" · ");
    s += '<span class="det"><br>Langzeit'
       + (lt.start ? " seit " + new Date(lt.start * 1000).toLocaleDateString("de-DE") : "")
       + ": entladen " + kWh(lt.dis_dc) + " → " + kWh(lt.dis_ac) + " kWh, geladen "
       + kWh(lt.chg_ac) + " → " + kWh(lt.chg_dc) + " kWh</span>";
  }
  if (e.full > 0 && e.full < 3600)
    s += '<span class="det"><br>Akku seit ' + fmtSince(e.full)
       + " voll – Entladen-Ø startet nach 60 min neu</span>";
  return s;
}

/* Strompreis im Akku (bat_cost.h): Deye gross, BYD in der Fusszeile.
 * Ohne Einspeiseverguetung rechnet die Firmware nicht. */
function ctTxt(x) { return x === null || x === undefined ? "–" : Number(x).toLocaleString("de-DE", { minimumFractionDigits: 1, maximumFractionDigits: 1 }) + " ct/kWh"; }
function renderBc(bc) {
  const e = $("tBc");
  if (!e) return;
  if (!bc) { e.hidden = true; return; }
  e.hidden = false;
  if (!bc.on) { tile("tBc", true, "–", "", "Einspeisevergütung im Reiter Einstellungen eintragen"); return; }
  const d = bc.deye, b = bc.byd;
  const eur = (x) => x === null || x === undefined ? "" : " · " + Number(x).toLocaleString("de-DE", { minimumFractionDigits: 2, maximumFractionDigits: 2 }) + " €";
  const part = (x) => fmt(x.grid, 0) + " % Netz";
  tile("tBc", d.ok, d.ok ? ctTxt(d.ct) : "–", "",
       (d.ok ? "Deye · " + part(d) + '<span class="det">' + eur(d.eur) + "</span>" : "Deye: noch kein Wert")
       + (b.ok ? "<br>BYD " + ctTxt(b.ct) + " · " + part(b) + '<span class="det">' + eur(b.eur) + "</span>" : ""));
}

function renderLive(l, served, why) {
  const st = $("lvState");
  if (!l) {
    /* Jeder Fehler hiess bisher "Firmware ohne /api/deye/live?" -- auch ein
     * Geraet, das gerade neu startet. Unterscheiden, und die Kacheln dimmen,
     * statt alte Zahlen als aktuell stehen zu lassen. */
    st.textContent = why === "net" ? "Live-Werte: keine Verbindung" : "Live-Werte nicht verfügbar";
    st.className   = "pill bad";
    $("lvInfo").textContent = why === "404" ? "Firmware ohne /api/deye/live?"
                            : why === "net" ? "Gerät antwortet nicht"
                            : ("Antwort " + why);
    $("lvTiles").classList.add("stale");
    return;
  }
  $("lvTiles").classList.remove("stale");
  const ok = !!(l.valid && l.online);
  st.textContent = ok ? "Wechselrichter antwortet"
                      : (l.valid ? "Wechselrichter antwortet NICHT" : "noch keine Antwort");
  st.className   = "pill " + (ok ? "ok" : "bad");
  $("lvInfo").textContent = l.valid
    ? "zuletzt gelesen vor " + (l.age / 1000).toFixed(1) + " s · RTU-Master pollt alle 2 s"
    : "Noch nichts gelesen — ist ein Bus im Master-Modus und der Deye angeschlossen?";

  const has = (bit) => ok && (l.blocks & bit);
  const inv = l.inv, ld = l.load, gr = l.grid, ba = l.bat;

  /* ---- Kacheln ---- */
  /* .det = Beiwerk (Frequenz, Spannung, Strom, Temperatur): am Telefon
   * ausgeblendet, dort zaehlen nur Leistungen und Ladestand. */
  tile("tInv", has(BLK.out), fmtW(inv.total), cls(inv.total),
       '<span class="det">' + fmt(inv.freq, 2) + " Hz am Ausgang</span>");

  const en = effNow(l);
  tile("tEff", has(BLK.bat) && has(BLK.out), en.val, "", en.dir + effStats(l.eff));


  renderBc(l.bc);

  tile("tBat", has(BLK.bat), fmtW(ba.p), cls(ba.p),
       fmt(ba.soc) + " % · " + (ba.p > 0.5 ? "entlädt" : (ba.p < -0.5 ? "lädt" : "Ruhe"))
       + '<span class="det"> · ' + fmt(ba.v, 2) + " V · " + fmt(ba.i, 1) + " A · "
       + fmt(ba.t, 1) + " °C</span>");

  /* ---- Gegenprobe: was wir senden vs. was er am CT sieht ----
   * Genau hier wird die Manipulation sichtbar (oder eben nicht). Der Deye
   * mittelt und rundet, also erst ab einer deutlichen Abweichung meckern. */
  const dl = $("lvDelta");
  if (has(BLK.grid) && served !== undefined && served !== null) {
    const diff = gr.ct_total - served;
    dl.innerHTML =
      "An den Deye gesendet: " + span(cls(served), fmtW(served)) +
      " &nbsp;→&nbsp; vom Deye am CT gemessen: " + span(cls(gr.ct_total), fmtW(gr.ct_total)) +
      " &nbsp;(Differenz " + fmt(diff) + " W)" +
      (Math.abs(diff) > 100
        ? " — kommt dauerhaft etwas anderes an als gesendet, stimmen Vorzeichen oder Phasenzuordnung nicht."
        : "");
  } else {
    dl.textContent = "";
  }

  /* ---- Phasentabelle. Die Netzspalten kommen aus einem anderen Register-
   * block als der Rest, also koennen sie einzeln veralten. ---- */
  const gs = has(BLK.grid) ? "" : " stale";
  const os = has(BLK.out)  ? "" : " stale";
  let h = "";
  for (let k = 0; k < 3; k++) {
    h += "<tr><td><b>" + PH[k] + "</b></td>" +
      td(span(cls(gr.ct[k]), fmt(gr.ct[k])), "big" + gs, "Netz CT [W]") +
      td(span(cls(gr.inner[k]), fmt(gr.inner[k])), gs.trim(), "Netz intern [W]") +
      td(span(cls(gr.p[k]),     fmt(gr.p[k])),     gs.trim(), "Netz gesamt [W]") +
      td(fmt(inv.v[k], 1), os.trim(), "WR U [V]") +
      td(fmt(inv.i[k], 2), os.trim(), "WR I [A]") +
      td(span(cls(inv.p[k]), fmt(inv.p[k])), "big" + os, "WR P [W]") +
      td(fmt(ld.p[k]),   os.trim(), "Last [W]") +
      td(fmt(ld.ups[k]), os.trim(), "Backup [W]") +
      "</tr>";
  }
  h += '<tr class="sum"><td>Summe</td>' +
    td(span(cls(gr.ct_total), fmt(gr.ct_total)), "big" + gs, "Netz CT [W]") +
    td(span(cls(gr.inner_total), fmt(gr.inner_total)), gs.trim(), "Netz intern [W]") +
    td(span(cls(gr.total),       fmt(gr.total)),       gs.trim(), "Netz gesamt [W]") +
    td("–", "", "WR U [V]") + td("–", "", "WR I [A]") +
    td(span(cls(inv.total), fmt(inv.total)), "big" + os, "WR P [W]") +
    td(fmt(ld.total),     os.trim(), "Last [W]") +
    td(fmt(ld.ups_total), os.trim(), "Backup [W]") +
    "</tr>";
  $("lvPhaseBody").innerHTML = h;

}

/* ---------- Polling ---------- */
/* Nacheinander, nicht parallel: der :80-Server hat vier Sockets, und zwei
 * gleichzeitige Anfragen pro Sekunde wuerden dem Browser eine zweite
 * Verbindung aufmachen, die neben OTA-Upload und Register-Export fehlt. */
/* Timeout pro Anfrage; ohne haengt ein Poll bei einem neustartenden Geraet
 * minutenlang und blockiert den Socket. AbortSignal.timeout fehlt in aelteren
 * Safaris -- dann eben ohne. */
function sig(ms) { try { return AbortSignal.timeout(ms); } catch (e) { return undefined; } }

/* Was abgefragt wird, richtet sich nach dem sichtbaren Reiter -- die Karten
 * dieses Moduls liegen in mehreren: "meter" = Live-Werte, "cfg" = Regelzaehler
 * und Manipulation, "inv" = Wirkungsgrad, "trace" = Modbus-Mitschnitt. */
let view = null;
async function poll() {
  const v = view, onLive = v === "meter";
  /* Die Wirkungsgradkurve entscheidet selbst, ob sie dran ist. */
  if (v === "inv") { if (window.effCurvePoll) await window.effCurvePoll(); return; }

  /* Live-Werte zuerst: die Geraetetabelle in render() zeigt den Deye mit an. */
  let live = null, liveWhy = "";
  if (onLive) try {
    const rl = await fetch("/api/deye/live", { cache: "no-store", signal: sig(4000) });
    if (rl.ok) live = await rl.json();
    else liveWhy = rl.status === 404 ? "404" : ("HTTP " + rl.status);
  } catch (e) { liveWhy = "net"; }

  let served = null, meters = null;
  try {
    const r = await fetch("/api/meter", { cache: "no-store", signal: sig(4000) });
    const d = await r.json();
    /* U/I der Phasentabelle kommen vom Netz-Zähler, der gerade regelt. */
    d.gridPh = d.meters.find(g => g.phases && g.act) || null;
    render(d, live);
    served = d.served.total;
    meters = d.meters;
  } catch (e) {
    $("pInfo").textContent = "keine Verbindung zum Gerät";
  }
  if (v === "trace") await pollTrace();
  if (!onLive) return;
  renderLive(live, served, liveWhy);
  if (window.emLiveTiles) window.emLiveTiles(live, meters);
}

/* ---------- Senden ---------- */
async function send(params, msg) {
  $("saveMsg").textContent = "…";
  try {
    const r = await fetch("/api/meter/manip?" + params, { method: "POST", cache: "no-store" });
    const d = await r.json();
    $("saveMsg").textContent = d.ok ? (msg || "gespeichert") : ("Fehler: " + (d.err || "?"));
  } catch (e) {
    $("saveMsg").textContent = "Fehler: keine Verbindung";
  }
  dirty = false;
  poll();
  setTimeout(() => { $("saveMsg").textContent = ""; }, 4000);
}

/* Leere oder unlesbare Felder gehen NICHT als 0 an den Wechselrichter: ein
 * geloeschter Sollwert waere sonst ein Netz-Sollwert von 0 W. Die Meldung
 * steht am Feld, gesendet wird nichts. Nur Bereich und Lesbarkeit werden
 * geprueft -- step="10" bleibt Schrittweite der Pfeile, kein Zwang. */
function formValid() {
  const fields = [$("sp")];
  for (let k = 0; k < 3; k++) if (!$("v" + k).disabled) fields.push($("v" + k));
  for (const el of fields) {
    const v = el.validity;
    if (el.value.trim() === "" || v.badInput || v.rangeOverflow || v.rangeUnderflow) {
      el.focus();
      $("saveMsg").textContent = "Bitte Zahl pruefen: " +
        (el.id === "sp" ? "Netz-Sollwert (±30000 W)" : "Wert " + PH[+el.id.slice(1)]);
      return false;
    }
  }
  return true;
}

function formParams() {
  const q = ["en=" + ($("mEn").checked ? 1 : 0), "sp=" + Math.round(+$("sp").value)];
  for (let k = 0; k < 3; k++) {
    q.push("m" + (k + 1) + "=" + $("m" + k).value);
    /* eine Nachkommastelle -- mehr speichert die Firmware nicht (%.1f) */
    q.push("v" + (k + 1) + "=" + (Math.round(+$("v" + k).value * 10) / 10));
  }
  return q.join("&");
}

buildManipRows();
$("btnSave").addEventListener("click", () => { if (formValid()) send(formParams()); });
/* Wirkungsgrad-Statistik von vorn. Nachfragen, weil am Telefon schnell
 * daneben getippt ist und die Summen dann weg sind. */
$("btnEffReset").addEventListener("click", () => {
  if (!confirm("Wirkungsgrad-Statistik (Entladen und Laden) auf null setzen?\n"
               + "Der Langzeit-Wert bleibt erhalten.")) return;
  fetch("/api/deye/eff/reset", { method: "POST", signal: sig(4000) })
    .then(r => { if (!r.ok) throw new Error("HTTP " + r.status); })
    .catch(err => alert("Zurücksetzen fehlgeschlagen: " + err.message));
});

$("btnOff").addEventListener("click", () => {
  $("mEn").checked = false;
  send("en=0", "Manipulation abgeschaltet");
});
$("btnReset").addEventListener("click", () => {
  for (let k = 0; k < 3; k++) { $("m" + k).value = 0; $("v" + k).value = 0; }
  $("mEn").checked = false;
  syncHints();
  send("en=0&m1=0&v1=0&m2=0&v2=0&m3=0&v3=0", "zurückgesetzt");
});

/* Nur im sichtbaren Tab pollen: der :80-Server hat vier Sockets, und ein
 * Sekundentakt im Hintergrund wuerde beim Register-Export oder einem OTA-Upload
 * genau den Slot wegnehmen, den die gerade brauchen.
 *
 * Selbst nachziehend statt setInterval: der naechste Poll startet erst, wenn
 * der vorige fertig ist. Mit setInterval stapelten sich bei einem langsamen
 * Geraet (OTA laeuft, RTU-Bus belegt) offene Anfragen, bis alle vier Sockets
 * dieser Seite gehoerten -- und Antworten kamen in falscher Reihenfolge an.
 * Jede Anfrage hat ausserdem ein Timeout, und ein Browser-Tab im Hintergrund
 * (document.hidden) pollt gar nicht. */
let polling = false, pollTimer = null, inFlight = false;
async function pollLoop() {
  if (!polling || inFlight) return;
  inFlight = true;
  clearTimeout(pollTimer);
  const v = view;
  try { if (!document.hidden) await poll(); } finally { inFlight = false; }
  if (polling && view !== v) pollLoop();     /* Reiter inzwischen gewechselt */
  else if (polling) pollTimer = setTimeout(pollLoop, view === "meter" ? 1000 : 3000);
}
/* v: "meter", "cfg", "inv", "trace" oder null (nichts davon sichtbar) */
window.meterView = function (v) {
  const changed = v !== view;
  view = v;
  polling = !!v;
  if (!changed) return;
  clearTimeout(pollTimer);
  pollTimer = null;
  if (v) pollLoop();       /* laeuft noch eine Runde, zieht die sofort nach */
};
document.addEventListener("visibilitychange", () => {
  if (!document.hidden && polling) { clearTimeout(pollTimer); pollLoop(); }
});
})();
