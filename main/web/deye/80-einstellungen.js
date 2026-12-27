
/* Geraete-Einstellungen (settings_web.c): GET /api/cfg, POST /api/cfg/<bereich>. */
(function () {
  const $ = (id) => document.getElementById(id);
  const esc = (s) => String(s == null ? "" : s).replace(/[&<>"']/g,
    (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
  const ROLE = ["Zähler am Netzübergabepunkt", "Zähler vor dem Wechselrichter", "Wechselrichter",
                "Batterie", "Zähler vor dem Deye-WR"];
  const RTU_ROLE = ["Master – liest den Deye", "Slave – Zähler für den Deye"];
  const BAUD = [4800, 9600, 19200, 38400];
  let C = null, editIdx = -2;            /* -2 = Formular zu, -1 = neues Geraet */

  function note(id, txt, keep) {
    $(id).textContent = txt;
    if (!keep) setTimeout(() => { if ($(id).textContent === txt) $(id).textContent = ""; }, 5000);
  }
  async function post(sec, body, msgId) {
    note(msgId, "…", true);
    try {
      const r = await fetch("/api/cfg/" + sec, { method: "POST", cache: "no-store",
        headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
      const d = await r.json();
      note(msgId, d.ok ? "gespeichert" : "Fehler: " + (d.err || "?"), !d.ok);
      lastStale = !d.ok && !!d.stale;
      return !!d.ok;
    } catch (e) {
      note(msgId, "Fehler: keine Verbindung", true);
      lastStale = false;
      return false;
    }
  }
  /* Der Server hat abgelehnt, weil die Geraeteliste inzwischen anders aussieht
     (zweiter Browser, Display): Formular schliessen, Liste neu holen, Meldung stehen lassen. */
  let lastStale = false;
  async function staleDev() {
    if (!lastStale) return;
    lastStale = false;
    const txt = $("gcDevMsg").textContent;
    closeDev();
    await load();
    $("gcDevMsg").textContent = "";
    note("gcDevStale", txt + " Die Liste oben ist jetzt aktuell.", true);
  }
  /* Welches Geraet gemeint ist: Position plus Fingerabdruck des Eintrags und der ganzen Liste (GET /api/cfg). */
  const devId = (i) => ({ idx: i, key: C.dev[i] ? C.dev[i].key : "", rev: C.dev_rev || "" });
  const num = (id) => { const v = $(id).value.trim(); return v === "" ? NaN : Number(v); };
  function okNum(id, lo, hi, what, msgId) {
    const v = num(id);
    if (!Number.isInteger(v) || v < lo || v > hi) { $(id).focus(); note(msgId, what + ": " + lo + " … " + hi, true); return false; }
    return true;
  }

  /* ---------- Modbus-TCP-Geraete ---------- */
  function renderDevs() {
    const d = C.dev;
    $("gcDevSum").textContent = d.length + " von " + C.dev_lim.max;
    $("gcDevAdd").disabled = d.length >= C.dev_lim.max;
    $("gcDevBody").innerHTML = d.map(x => {
      const tags = [];
      if (!x.en) tags.push("aus");
      if (x.ctrl) tags.push('<span class="pill ok">regelt</span>');
      if (x.inv) tags.push("Vorzeichen umgekehrt");
      return "<tr" + (x.en ? "" : ' class="off"') + "><td style=\"text-align:left;\">" + esc(x.name || "–") + "</td>" +
        "<td style=\"text-align:left;\">" + esc(C.mfrs[x.mfr] || "?") + "</td>" +
        "<td style=\"text-align:left;\">" + esc(ROLE[x.role] || "?") + "</td>" +
        "<td style=\"text-align:left;\">" + esc(x.ip) + ":" + x.port + "</td><td>" + x.slave + "</td><td>" + x.poll + "</td>" +
        "<td style=\"text-align:left;\">" + tags.join(" · ") + "</td>" +
        '<td><button type="button" class="mini gcDevEdit" data-i="' + x.idx + '">Bearbeiten</button></td></tr>';
    }).join("") || '<tr><td colspan="8" class="hint">Noch keine Geräte.</td></tr>';
    document.querySelectorAll(".gcDevEdit").forEach(b => b.addEventListener("click", () => openDev(+b.dataset.i)));
  }
  function syncDevForm() {
    const role = +$("gcDRole").value, ctrlRole = role === 0 || role === 4;
    $("gcDCtrlWrap").hidden = role !== 0;
    $("gcDPoll").max = ctrlRole ? C.dev_lim.poll_ctrl_max : C.dev_lim.poll_max;
    $("gcDHint").textContent = ctrlRole
      ? "Dieses Gerät geht in die Regelung: Abfrage höchstens alle " + C.dev_lim.poll_ctrl_max + " ms."
      : "";
    if (ctrlRole && num("gcDPoll") > C.dev_lim.poll_ctrl_max) $("gcDPoll").value = C.dev_lim.poll_ctrl_max;
  }
  function openDev(i) {
    editIdx = i;
    $("gcDevStale").textContent = "";
    const x = i >= 0 ? C.dev[i] : { name: "", ip: "", port: 502, slave: 1, mfr: 0, role: 2, en: 1, poll: 2000, tmo: 500, inv: 0, ctrl: 0 };
    $("gcDevTitle").textContent = i >= 0 ? "Gerät bearbeiten: " + (x.name || x.ip) : "Neues Gerät";
    $("gcDMfr").innerHTML = C.mfrs.map((n, k) => '<option value="' + k + '">' + esc(n) + "</option>").join("");
    $("gcDRole").innerHTML = ROLE.map((n, k) => '<option value="' + k + '">' + esc(n) + "</option>").join("");
    $("gcDName").value = x.name; $("gcDIp").value = x.ip; $("gcDPort").value = x.port; $("gcDSlave").value = x.slave;
    $("gcDMfr").value = x.mfr; $("gcDRole").value = x.role; $("gcDPoll").value = x.poll; $("gcDTmo").value = x.tmo;
    $("gcDEn").checked = !!x.en; $("gcDInv").checked = !!x.inv; $("gcDCtrl").checked = !!x.ctrl;
    $("gcDDel").hidden = i < 0;
    $("gcDevForm").hidden = false;
    syncDevForm();
    $("gcDName").focus();
  }
  function closeDev() { editIdx = -2; $("gcDevForm").hidden = true; }
  async function saveDev() {
    if (!/^\d{1,3}(\.\d{1,3}){3}$/.test($("gcDIp").value.trim())) { $("gcDIp").focus(); note("gcDevMsg", "IP-Adresse prüfen", true); return; }
    if (!okNum("gcDPort", 1, 65535, "Port", "gcDevMsg") || !okNum("gcDSlave", 1, 247, "Slave-ID", "gcDevMsg") ||
        !okNum("gcDPoll", C.dev_lim.poll_min, C.dev_lim.poll_max, "Poll", "gcDevMsg") ||
        !okNum("gcDTmo", C.dev_lim.tmo_min, C.dev_lim.tmo_max, "Timeout", "gcDevMsg")) return;
    const role = +$("gcDRole").value;
    const wasCtrl = editIdx >= 0 && C.dev[editIdx].ctrl, nowCtrl = role === 0 && $("gcDCtrl").checked;
    if (nowCtrl && !wasCtrl && !confirm("Der Deye regelt dann auf dieses Gerät. Speichern?")) return;
    const body = { ...(editIdx >= 0 ? devId(editIdx) : { idx: -1 }), name: $("gcDName").value.trim(), ip: $("gcDIp").value.trim(),
      port: num("gcDPort"), slave: num("gcDSlave"), mfr: +$("gcDMfr").value, role: role,
      poll: num("gcDPoll"), tmo: num("gcDTmo"), en: $("gcDEn").checked ? 1 : 0,
      inv: $("gcDInv").checked ? 1 : 0, ctrl: nowCtrl ? 1 : 0 };
    $("gcDevStale").textContent = "";
    if (await post("dev", body, "gcDevMsg")) { closeDev(); load(); D.meters = null; } else await staleDev();
  }
  async function delDev() {
    const x = C.dev[editIdx];
    if (!x) return;
    let q = "Gerät „" + (x.name || x.ip) + "“ löschen?";
    if (x.ctrl) q += "\n\nAuf dieses Gerät regelt der Deye gerade.";
    q += "\n\nPV-Felder des Energiemanagers, die an diesem Gerät messen, verlieren ihre Messung, " +
         "bis es wieder in der Liste steht.";
    if (!confirm(q)) return;
    $("gcDevStale").textContent = "";
    if (await post("dev", { ...devId(editIdx), del: 1 }, "gcDevMsg")) { closeDev(); load(); D.meters = null; } else await staleDev();
  }

  /* ---------- Modbus RTU ---------- */
  function renderRtu() {
    const r = C.rtu;
    $("gcRtuBody").innerHTML = r.bus.map((b, i) =>
      "<tr><td style=\"text-align:left;\">Bus " + (i + 1) + " (Klemmen " + "AB"[i] + ")</td>" +
      '<td><input type="checkbox" id="gcRtuEn' + i + '"' + (b.en ? " checked" : "") + "></td>" +
      '<td style="text-align:left;"><select id="gcRtuRole' + i + '">' + RTU_ROLE.map((n, k) =>
        '<option value="' + k + '"' + (k === b.role ? " selected" : "") + ">" + esc(n) + "</option>").join("") + "</select></td>" +
      '<td><input type="number" id="gcRtuId' + i + '" min="1" max="247" step="1" value="' + b.id + '" style="width:80px;"></td>' +
      '<td><select id="gcRtuBaud' + i + '">' + BAUD.map(v =>
        '<option value="' + v + '"' + (v === b.baud ? " selected" : "") + ">" + v + "</option>").join("") + "</select></td></tr>").join("");
    $("gcRtuHold").value = String(r.hold === 0 ? r.hold_default : r.hold);
    if (!$("gcRtuHold").value) $("gcRtuHold").value = "60";
    $("gcRtuSum").textContent = r.bus.map((b, i) => "Bus " + (i + 1) + ": " + (b.en ? (b.role ? "Slave" : "Master") : "aus")).join(" · ");
  }
  async function saveRtu() {
    const bus = [];
    for (let i = 0; i < C.rtu.bus.length; i++) {
      if (!okNum("gcRtuId" + i, 1, 247, "Slave-ID Bus " + (i + 1), "gcRtuMsg")) return;
      bus.push({ en: $("gcRtuEn" + i).checked ? 1 : 0, role: +$("gcRtuRole" + i).value, id: num("gcRtuId" + i), baud: +$("gcRtuBaud" + i).value });
    }
    const changed = bus.some((b, i) => { const o = C.rtu.bus[i]; return b.en !== o.en || b.role !== o.role || b.id !== o.id || b.baud !== o.baud; });
    if (changed && !confirm("Das ändert die Verbindung zum Deye. Bei einem falschen Wert bekommt er keinen Zählerwert mehr. Speichern?")) return;
    if (await post("rtu", { bus: bus, hold: +$("gcRtuHold").value }, "gcRtuMsg")) load();
  }

  /* ---------- MQTT ---------- */
  function renderMqtt() {
    const m = C.mqtt;
    $("gcMHost").value = m.host; $("gcMPort").value = m.port; $("gcMUser").value = m.user; $("gcMBase").value = m.base;
    $("gcMPass").value = ""; $("gcMPass").placeholder = m.pass_set ? "gesetzt – leer = unverändert" : "nicht gesetzt";
    $("gcMEn").checked = !!m.en; $("gcMRetain").checked = !!m.retain; $("gcMDisc").checked = !!m.disc;
    $("gcMLwt").checked = !!m.lwt; $("gcMCtrl").checked = !m.deny;
    $("gcMqttSum").textContent = !m.en ? "aus" : (m.connected ? "verbunden mit " : "nicht verbunden – ") + m.host;
  }
  async function saveMqtt() {
    if (!okNum("gcMPort", 1, 65535, "Port", "gcMMsg")) return;
    if ($("gcMEn").checked && !$("gcMHost").value.trim()) { $("gcMHost").focus(); note("gcMMsg", "Broker fehlt", true); return; }
    const body = { en: $("gcMEn").checked ? 1 : 0, host: $("gcMHost").value.trim(), port: num("gcMPort"),
      user: $("gcMUser").value, base: $("gcMBase").value.trim(), retain: $("gcMRetain").checked ? 1 : 0,
      disc: $("gcMDisc").checked ? 1 : 0, lwt: $("gcMLwt").checked ? 1 : 0, deny: $("gcMCtrl").checked ? 0 : 1 };
    if ($("gcMPass").value) body.pass = $("gcMPass").value;
    if (await post("mqtt", body, "gcMMsg")) setTimeout(load, 2500);     /* Verbindung braucht einen Moment */
  }

  /* ---------- Display ---------- */
  function renderDisp() {
    const d = C.disp;
    $("gcBright").min = d.bright_min; $("gcBright").value = d.bright; $("gcBrightV").textContent = d.bright + " %";
    $("gcContrast").value = d.contrast; $("gcContrastV").textContent = d.contrast + " %";
    $("gcSleep").value = String(d.sleep); $("gcOrient").value = String(d.orient);
    $("gcDispSum").textContent = "Helligkeit " + d.bright + " %";
  }
  async function setDisp(key, val) { if (await post("disp", { [key]: val }, "gcDispMsg")) C.disp[key] = val; }

  /* ---------- Zeit ---------- */
  function renderNtp() {
    const n = C.ntp;
    $("gcNTz").innerHTML = n.tzs.map((t, k) => '<option value="' + k + '">' + esc(t) + "</option>").join("");
    $("gcNTz").value = String(n.tz); $("gcNServer").value = n.server; $("gcNEn").checked = !!n.en;
    $("gcNtpSum").textContent = (n.en ? n.server : "aus") + " · " + (n.tzs[n.tz] || "");
  }
  async function saveNtp() {
    if ($("gcNEn").checked && !$("gcNServer").value.trim()) { $("gcNServer").focus(); note("gcNMsg", "Server fehlt", true); return; }
    if (await post("ntp", { en: $("gcNEn").checked ? 1 : 0, tz: +$("gcNTz").value, server: $("gcNServer").value.trim() }, "gcNMsg")) load();
  }

  /* ---------- WLAN ---------- */
  function renderWifi() {
    const w = C.wifi;
    $("gcWifiSum").textContent = w.connected ? w.ssid + " · " + w.ip + " · " + w.rssi + " dBm" : "nicht verbunden";
    $("gcWifiBody").innerHTML = w.saved.map((s, i) => {
      const cur = w.connected && s === w.ssid;
      return "<tr><td style=\"text-align:left;\">" + esc(s) + "</td><td style=\"text-align:left;\">" +
        (cur ? '<span class="pill ok">verbunden</span> ' + esc(w.ip) + " · " + w.rssi + " dBm" : "gespeichert") + "</td><td>" +
        (cur ? "" : '<button type="button" class="mini gcWCon" data-i="' + i + '">Verbinden</button> ' +
                    '<button type="button" class="mini gcWDel" data-i="' + i + '">Vergessen</button>') + "</td></tr>";
    }).join("") || '<tr><td colspan="3" class="hint">Kein Netz gespeichert.</td></tr>';
    document.querySelectorAll(".gcWCon").forEach(b => b.addEventListener("click", async () => {
      const s = C.wifi.saved[+b.dataset.i];
      if (!confirm("Mit „" + s + "“ verbinden? Die Seite ist danach unter der Adresse erreichbar, die das Gerät in diesem Netz bekommt.")) return;
      if (await post("wifi", { connect: s }, "gcWMsg")) setTimeout(load, 8000);
    }));
    document.querySelectorAll(".gcWDel").forEach(b => b.addEventListener("click", async () => {
      const s = C.wifi.saved[+b.dataset.i];
      if (!confirm("Netz „" + s + "“ vergessen?")) return;
      if (await post("wifi", { del: s }, "gcWMsg")) load();
    }));
  }
  async function addWifi() {
    const ssid = $("gcWSsid").value, psk = $("gcWPsk").value;
    if (!ssid) { $("gcWSsid").focus(); note("gcWMsg", "Name fehlt", true); return; }
    if (psk && psk.length < 8) { $("gcWPsk").focus(); note("gcWMsg", "Passwort: mindestens 8 Zeichen", true); return; }
    if (!confirm("Netz „" + ssid + "“ speichern und sofort dorthin wechseln?")) return;
    if (await post("wifi", { add: { ssid: ssid, psk: psk } }, "gcWMsg")) { $("gcWSsid").value = ""; $("gcWPsk").value = ""; setTimeout(load, 8000); }
  }

  /* ---------- VPN ---------- */
  function renderWg() {
    const g = C.wg;
    $("gcGPriv").value = ""; $("gcGPriv").placeholder = g.priv_set ? "gesetzt – leer = unverändert" : "nicht gesetzt";
    $("gcGPsk").value = "";  $("gcGPsk").placeholder  = g.psk_set ? "gesetzt – leer = unverändert" : "nicht gesetzt";
    $("gcGPub").value = g.pub; $("gcGAddr").value = g.addr; $("gcGMask").value = g.mask; $("gcGEnd").value = g.endpoint;
    $("gcGPort").value = g.port; $("gcGKa").value = g.keepalive; $("gcGEn").checked = !!g.en;
    $("gcWgSum").textContent = !g.en ? "aus" : (g.up ? "Tunnel steht" : "kein Handshake");
  }
  async function saveWg() {
    if (!okNum("gcGPort", 1, 65535, "Port", "gcGMsg") || !okNum("gcGKa", 0, 65535, "Keepalive", "gcGMsg")) return;
    const body = { en: $("gcGEn").checked ? 1 : 0, pub: $("gcGPub").value.trim(), addr: $("gcGAddr").value.trim(),
      mask: $("gcGMask").value.trim(), endpoint: $("gcGEnd").value.trim(), port: num("gcGPort"), keepalive: num("gcGKa") };
    if ($("gcGPriv").value) body.priv = $("gcGPriv").value.trim();
    if ($("gcGPsk").value)  body.psk  = $("gcGPsk").value.trim();
    if (await post("wg", body, "gcGMsg")) setTimeout(load, 2500);
  }

  async function load() {
    try {
      const r = await fetch("/api/cfg", { cache: "no-store" });
      C = await r.json();
    } catch (e) { return; }
    renderDevs(); renderRtu(); renderMqtt(); renderDisp(); renderNtp(); renderWifi(); renderWg();
  }

  $("gcDevAdd").addEventListener("click", () => openDev(-1));
  $("gcDCancel").addEventListener("click", closeDev);
  $("gcDSave").addEventListener("click", saveDev);
  $("gcDDel").addEventListener("click", delDev);
  $("gcDRole").addEventListener("change", syncDevForm);
  $("gcRtuSave").addEventListener("click", saveRtu);
  $("gcMSave").addEventListener("click", saveMqtt);
  $("gcNSave").addEventListener("click", saveNtp);
  $("gcWAdd").addEventListener("click", addWifi);
  $("gcGSave").addEventListener("click", saveWg);
  $("gcBright").addEventListener("input", () => { $("gcBrightV").textContent = $("gcBright").value + " %"; });
  $("gcBright").addEventListener("change", () => setDisp("bright", +$("gcBright").value));
  $("gcContrast").addEventListener("input", () => { $("gcContrastV").textContent = $("gcContrast").value + " %"; });
  $("gcContrast").addEventListener("change", () => setDisp("contrast", +$("gcContrast").value));
  $("gcSleep").addEventListener("change", () => setDisp("sleep", +$("gcSleep").value));
  $("gcOrient").addEventListener("change", () => setDisp("orient", +$("gcOrient").value));
  /* Beim Oeffnen des Reiters neu laden, solange kein Formular offen ist. */
  document.querySelectorAll('.tabs button[data-tab="cfg"]').forEach(b =>
    b.addEventListener("click", () => { if (editIdx === -2) load(); }));
  load();
})();

/* ---------- Was aendert "Normal"? (GET /api/deye/normal, liest nur) ---------- */
(function () {
  const btn = document.getElementById("dnBtn");
  if (!btn) return;
  const msg = document.getElementById("dnMsg"), out = document.getElementById("dnOut"), body = document.getElementById("dnBody");
  const h = t => String(t == null ? "" : t).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
  const MODE = { 2: "Zero Export to CT", 3: "Selling First" };
  function val(r, v) {
    if (v == null) return "nicht lesbar";
    if (r.reg === 142) return (MODE[v] || "Modus") + " (" + v + ")";
    if (r.reg >= 172 && r.reg <= 177) return v ? "ein (" + v + ")" : "aus";
    return v + (r.unit ? " " + r.unit : "");
  }
  btn.addEventListener("click", async () => {
    btn.disabled = true;
    msg.textContent = "liest den Deye \u2026 (einige Sekunden)";
    try {
      const c = new AbortController(); setTimeout(() => c.abort(), 20000);
      const r = await fetch("/api/deye/normal", { cache: "no-store", signal: c.signal });
      if (!r.ok) throw new Error("HTTP " + r.status);
      const d = await r.json();
      if (!d.ok) { msg.textContent = "Fehler: " + (d.err || "?"); out.hidden = true; return; }
      body.innerHTML = (d.rows || []).map(x => {
        const st = x.differs ? ' style="background:rgba(245,200,66,.18);font-weight:600;"' : (x.known ? "" : ' class="hint"');
        return "<tr" + st + "><td>" + h(x.name) + ' <span class="hint">(' + x.reg + ")</span></td><td>" + h(val(x, x.known ? x.have : null)) +
               "</td><td>" + h(val(x, x.normal)) + (x.differs ? " \u25c0 \u00e4ndert sich" : "") + "</td></tr>";
      }).join("");
      out.hidden = false;
      msg.textContent = (d.diff ? d.diff + " Einstellung" + (d.diff === 1 ? "" : "en") + " w\u00fcrde" + (d.diff === 1 ? "" : "n") + " sich \u00e4ndern"
                                : "Nichts w\u00fcrde sich \u00e4ndern") +
                        (d.unknown ? " \u00b7 " + d.unknown + " nicht lesbar" : "") +
                        (d.why_txt ? " \u00b7 Normal schreibt: " + d.why_txt : "") + " \u00b7 gelesen " +
                        new Date().toLocaleTimeString("de-DE", { hour: "2-digit", minute: "2-digit", second: "2-digit" });
    } catch (e) {
      msg.textContent = "Fehler: " + (e.name === "AbortError" ? "keine Antwort" : e.message);
    } finally { btn.disabled = false; }
  });
})();

/* ---------- Eigenes Normalprofil (GET /api/deye/normal?status=1, POST ?do=read|save|delete) ---------- */
(function () {
  const box = document.getElementById("npBox");
  if (!box) return;
  const $ = id => document.getElementById(id);
  const state = $("npState"), own = $("npOwn"), msg = $("npMsg"), out = $("npOut"), body = $("npBody"), bind = $("npBind");
  const bRead = $("npRead"), bDel = $("npDel"), bSave = $("npSave"), bCancel = $("npCancel"), chk = $("npChk"), saveRow = $("npSaveRow");
  const h = t => String(t == null ? "" : t).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
  const MODE = { 2: "Zero Export to CT", 3: "Selling First" };
  let token = 0;                            /* gehoert zu genau der angezeigten Lesung */
  function val(r, v) {
    if (v == null) return "nicht lesbar";
    if (r.reg === 142) return (MODE[v] || "Modus") + " (" + v + ")";
    if (r.reg >= 172 && r.reg <= 177) return v ? "ein (" + v + ")" : "aus";
    return v + (r.unit ? " " + r.unit : "");
  }
  function target(bus, slave, sn) {
    return "Bus " + bus + ", Adresse " + slave + (sn ? ", Seriennummer " + sn : ", ohne Seriennummer (nicht lesbar \u2013 Bindung nur an Bus und Adresse)");
  }
  function show(p) {
    if (!p) return;
    state.textContent = p.why_txt + (p.last_txt ? " \u00b7 letztes Normal: " + p.last_txt : "");
    state.style.color = p.stored && p.why !== 1 ? "#f5c842" : "";
    bDel.hidden = !p.stored;
    if (p.stored) {
      const d = (p.vals || []).filter(x => x.own !== x.fixed).map(x => h(x.name) + " " + h(val(x, x.own)) + " (fest: " + h(val(x, x.fixed)) + ")");
      own.innerHTML = "Gespeichert f\u00fcr " + h(target(p.bus, p.slave, p.sn)) + ". " +
                      (d.length ? "Abweichend vom festen Profil: " + d.join(", ") + "." : "Alle Werte entsprechen dem festen Profil.");
    } else own.textContent = "";
  }
  function discard() { token = 0; out.hidden = true; chk.checked = false; bSave.disabled = true; }
  async function call(method, query, ms) {
    const c = new AbortController(); setTimeout(() => c.abort(), ms);
    const r = await fetch("/api/deye/normal" + query, { method: method, cache: "no-store", signal: c.signal });
    if (!r.ok) throw new Error("HTTP " + r.status);
    return r.json();
  }
  const fail = e => { msg.textContent = "Fehler: " + (e.name === "AbortError" ? "keine Antwort" : e.message); };
  async function load() {
    try { show((await call("GET", "?status=1", 6000)).profile); } catch (e) { state.textContent = "Status nicht lesbar"; }
  }
  const VERDICT = ["in Ordnung", "nicht lesbar", "au\u00dferhalb des zul\u00e4ssigen Bereichs", "Netzladen ist im Ger\u00e4t ein \u2013 wird als \u201eaus\u201c gespeichert"];
  bRead.addEventListener("click", async () => {
    bRead.disabled = true; discard();
    msg.textContent = "liest den Deye \u2026 (einige Sekunden)";
    try {
      const d = await call("POST", "?do=read", 25000);
      show(d.profile);
      const rows = d.rows || [];
      body.innerHTML = rows.map(x => {
        const bad = x.verdict === 1 || x.verdict === 2, note = x.verdict === 3;
        const st = bad ? ' style="background:rgba(255,85,85,.18);font-weight:600;"' : (note || (x.known && x.store !== x.fixed)) ? ' style="background:rgba(245,200,66,.18);"' : "";
        return "<tr" + st + "><td>" + h(x.name) + ' <span class="hint">(' + x.reg + ")</span></td><td>" + h(val(x, x.fixed)) + "</td><td>" +
               h(val(x, x.known ? x.have : null)) + "</td><td>" + (bad ? "\u2013" : h(val(x, x.store))) + "</td><td>" + h(VERDICT[x.verdict] || "?") +
               (x.verdict === 2 ? " (" + x.lo + (x.hi !== x.lo ? "\u2026" + x.hi : "") + ")" : "") + "</td></tr>";
      }).join("");
      out.hidden = !rows.length;
      token = d.ok ? d.token : 0;
      saveRow.style.display = token ? "flex" : "none";   /* inline display:flex schlaegt das hidden-Attribut */
      bind.textContent = rows.length ? "Gelesen von " + target(d.bus, d.slave, d.sn) + ". Noch ist nichts gespeichert." : "";
      msg.textContent = d.ok ? "Gelesen " + new Date().toLocaleTimeString("de-DE", { hour: "2-digit", minute: "2-digit", second: "2-digit" }) +
                               " \u00b7 bitte pr\u00fcfen und best\u00e4tigen (10 Minuten g\u00fcltig)"
                             : "Nicht \u00fcbernehmbar: " + (d.err || "?");
    } catch (e) { fail(e); } finally { bRead.disabled = false; }
  });
  chk.addEventListener("change", () => { bSave.disabled = !(chk.checked && token); });
  bCancel.addEventListener("click", () => { discard(); msg.textContent = "Verworfen \u2013 nichts gespeichert"; });
  bSave.addEventListener("click", async () => {
    if (!token || !chk.checked) return;
    bSave.disabled = true;
    try {
      const d = await call("POST", "?do=save&token=" + token, 8000);
      show(d.profile);
      if (d.ok) { discard(); msg.textContent = "Gespeichert \u2013 \u201eNormal\u201c schreibt ab jetzt dieses Profil"; }
      else { token = 0; saveRow.style.display = "none"; msg.textContent = "Nicht gespeichert: " + (d.err || "?"); }
    } catch (e) { fail(e); bSave.disabled = !chk.checked; }
  });
  bDel.addEventListener("click", async () => {
    if (!confirm("Eigenes Normalprofil l\u00f6schen? \u201eNormal\u201c schreibt danach wieder das feste Profil (13 % in allen Zeitfenstern, 20000 W, 40 A).")) return;
    bDel.disabled = true;
    try {
      const d = await call("POST", "?do=delete", 8000);
      show(d.profile); discard();
      msg.textContent = d.ok ? "Gel\u00f6scht \u2013 es gilt das feste Profil" : "Nicht gel\u00f6scht: " + (d.err || "?");
    } catch (e) { fail(e); } finally { bDel.disabled = false; }
  });
  load();
})();

/* ---------- Wer regelt gerade? (GET /api/em/who, POST /api/em/pause) ---------- */
(function () {
  const box = document.getElementById("whoBox");
  if (!box) return;
  const lines = document.getElementById("whoLines"), logBody = document.getElementById("whoLog");
  const msg = document.getElementById("whoMsg"), resume = document.getElementById("whoResume");
  const h = t => String(t == null ? "" : t).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
  const COL = ["inherit", "#f5c842", "#ff5555"];
  const pauseBox = document.getElementById("whoPause");
  let pending = null;                       /* Minuten oder "h6", auf deren Bestaetigung gewartet wird */
  let next6 = { t: 0, txt: "" };            /* naechstes 06:00 in Anlagenzeit (GET /api/em/who) */
  /* Je Speicher die Fakten nebeneinander (deye_facts / byd_facts): Zielgeraet,
     letzter gueltiger Ladestand mit Alter, angefordert gegen bestaetigt, Grund
     einer offenen Ruecknahme. */
  const REQ = ["\u2013", "Laden", "Entladen", "Entladesperre"];
  function age(s) {
    if (s == null) return "";
    return s < 5 ? " (aktuell)" : s < 120 ? " (vor " + s + " s)" : s < 7200 ? " (vor " + Math.round(s / 60) + " min)"
         : " (vor " + Math.round(s / 3600) + " h)";
  }
  function pw(dir, w) { return REQ[dir] + (dir && dir !== 3 && w > 0 ? " " + (w / 1000).toFixed(1) + " kW" : ""); }
  function facts(f) {
    if (!f) return "";
    const r = [];
    r.push("Ziel: " + h(f.dev));
    r.push("Ladestand: " + (f.soc == null ? "kein g\u00fcltiger Wert seit dem Start" : f.soc.toFixed(0) + " %" + age(f.soc_age)));
    let p = "angefordert: " + pw(f.req, f.req_w);
    if (f.req) {
      p += " \u00b7 best\u00e4tigt: " + (f.conf ? pw(f.conf, f.conf_w) + age(f.conf_age) : "noch nichts");
      if (!f.confirmed) p += ' <b style="color:' + COL[1] + '">(Anforderung nicht best\u00e4tigt)</b>';
    } else if (f.conf) p += " \u00b7 noch im Ger\u00e4t: " + pw(f.conf, f.conf_w);
    r.push(p);
    if (f.undo) r.push('<b style="color:' + COL[2] + '">R\u00fccknahme offen:</b> ' + h(f.undo_txt));
    return '<div class="hint" style="margin:0 0 4px 12px;">' + r.join("<br>") + "</div>";
  }
  function one(w, f) {
    if (!w) return "";
    return '<div style="margin:2px 0;"><b style="color:' + COL[w.level || 0] + '">' + h(w.line) + "</b>" +
           (w.detail ? '<br><span class="hint">' + h(w.detail) + "</span>" : "") + "</div>" + facts(f);
  }
  function fmtT(e) {
    if (e.t > 1700000000) {
      const d = new Date(e.t * 1000);
      return d.toLocaleDateString("de-DE", { day: "2-digit", month: "2-digit" }) + " " +
             d.toLocaleTimeString("de-DE", { hour: "2-digit", minute: "2-digit", second: "2-digit" });
    }
    return "+" + e.up + " s";
  }
  async function load() {
    try {
      const c = new AbortController(); setTimeout(() => c.abort(), 6000);
      const r = await fetch("/api/em/who", { cache: "no-store", signal: c.signal });
      if (!r.ok) throw new Error("HTTP " + r.status);
      const d = await r.json();
      lines.innerHTML = one(d.deye, d.deye_facts) + one(d.byd, d.byd_facts) + (d.auto && d.auto.show ? one(d.auto) : "");
      resume.hidden = !d.pause_until;
      /* Ende in Anlagenzeit, vom ESP als Text geliefert (nicht im Browser umgerechnet). */
      next6 = { t: d.pause_next6 || 0, txt: d.pause_next6_txt || "" };
      pauseBox.hidden = !d.pause_until;
      pauseBox.textContent = d.pause_until
        ? "Automatisches Laden pausiert bis " + (d.pause_until_txt || "?") + " (Uhr der Anlage) \u00b7 endet bei Neustart des Displays"
        : "";
      const L = d.log || [];
      logBody.innerHTML = L.length
        ? L.map(e => "<tr><td class=\"hint\" style=\"white-space:nowrap;\">" + h(fmtT(e)) + "</td><td>" + h(e.src) +
                     "</td><td>" + h(e.text) + "</td></tr>").join("")
        : '<tr><td class="hint">noch keine Eintr\u00e4ge seit dem Neustart</td></tr>';
      box.dataset.who = JSON.stringify({ deye: d.deye, byd: d.byd });
    } catch (e) { lines.textContent = "Wer regelt gerade? \u2013 nicht abrufbar (" + e.message + ")"; }
  }
  box.querySelectorAll("button[data-pause]").forEach(b => b.addEventListener("click", async () => {
    /* "h6" = bis zum naechsten 06:00 Uhr; den Zeitpunkt bestimmt der ESP in
       der Zeitzone der Anlage (frueher: Browserzeit, auf 24 h gekappt). */
    const h6 = b.dataset.pause === "h6";
    const min = h6 ? "h6" : +b.dataset.pause;
    /* Vor der Bestaetigung zeigen, bis wann pausiert wird und welche laufenden Auftraege enden. */
    if (min !== 0 && pending !== min) {
      let end;
      if (h6) {
        await load();                       /* frisches Enddatum vom ESP */
        if (!next6.t || !next6.txt) { msg.textContent = "Uhrzeit der Anlage noch nicht gestellt \u2013 \u201ebis 06:00 Uhr\u201c geht erst danach."; return; }
        end = "Pause bis " + next6.txt + " (Uhr der Anlage). ";
      } else {
        end = "Pause f\u00fcr " + (min % 60 ? min + " min" : (min / 60) + " h") + ". ";
      }
      let w = {};
      try { w = JSON.parse(box.dataset.who || "{}"); } catch (e) {}
      const run = [w.deye, w.byd].filter(x => x && x.show && /Preisschwelle|Ladeplan/.test(x.line)).map(x => x.line);
      pending = min;
      msg.textContent = end + (run.length ? "Endet dabei: " + run.join("; ") + ". " : "Kein laufender Automatik-Auftrag. ") +
                        "Sperren und Grenzen von Hand bleiben. Die Pause endet auch bei einem Neustart des Displays. " +
                        "Zum Best\u00e4tigen noch einmal dr\u00fccken.";
      setTimeout(() => { if (pending === min) { pending = null; msg.textContent = ""; } }, 15000);
      return;
    }
    pending = null;
    msg.textContent = "\u2026";
    try {
      const r = await fetch("/api/em/pause?" + (h6 ? "until_hour=6" : "min=" + min), { method: "POST" });
      const d = await r.json();
      msg.textContent = d.ok ? (d.msg || "") : "Fehler: " + (d.err || "?");
      if (d.ok && d.msg) setTimeout(() => { if (msg.textContent === d.msg) msg.textContent = ""; }, 8000);
    } catch (e) { msg.textContent = "Fehler: keine Verbindung"; }
    load();
  }));
  load();
  setInterval(() => { if (!document.hidden && box.offsetParent !== null) load(); }, 5000);
})();

/* ---------- 4.4 Einmalige Reserve mit Termin ---------- */
(function () {
  const box = document.getElementById("rsvBox");
  if (!box) return;
  const g = (id) => document.getElementById(id);
  const msg = g("rsvMsg"), at = g("rsvAt"), soc = g("rsvSoc");
  /* Drei Zustaende, getrennt gezeigt (B2): GESPEICHERT (aus den Einstellungen,
     in jeder Betriebsart; danach richtet sich der Loeschknopf), BERECHNET
     (erreichbar oder nicht -- oder gerade nicht berechenbar) und AUSFUEHRUNG
     (was die Automatik jetzt damit tut). */
  const ST = { 1: "abgelaufen",
               2: "derzeit nicht berechenbar (Ladestand oder Kapazit\u00e4t des BYD unbekannt)",
               3: "wartet, bis Preise bis zum Termin bekannt sind",
               4: "erreichbar", 5: "NICHT erreichbar",
               6: "derzeit nicht berechenbar (keine aktuellen Preise oder Plandaten)" };
  const EX = { 1: "Energiemanager aus: wird weder berechnet noch ausgef\u00fchrt",
               2: "Nur planen: es wird nichts automatisch ausgef\u00fchrt",
               3: "BYD-Steuerung ist aus: wird nicht ausgef\u00fchrt",
               4: "Automatik pausiert: wird derzeit nicht ausgef\u00fchrt",
               5: "Automatik: wartet auf das Ladefenster",
               6: "Automatik: BYD l\u00e4dt jetzt f\u00fcr die Reserve",
               7: "Automatik: Entladen des BYD ist jetzt f\u00fcr die Reserve gesperrt",
               8: "Termin vorbei: wird nicht mehr ausgef\u00fchrt" };
  function hm(t) { const d = new Date(t * 1000); return d.toLocaleString("de-DE", { weekday: "short", hour: "2-digit", minute: "2-digit" }); }
  /* Jedes Ladefenster fuer sich: zwei getrennte guenstige Viertelstunden sind
     zwei Fenster, keine Spanne vom ersten bis zum letzten. Aeltere Firmware
     liefert nur from/to. */
  function wins(r, mine) {
    const one = (w) => mine ? hm(w.from) + " bis " + hm(w.to) : w.from_txt + " bis " + w.to_txt;
    if (Array.isArray(r.win) && r.win.length) {
      const more = (r.nwin || r.win.length) - r.win.length;
      return (r.win.length > 1 ? r.win.length + (more > 0 ? "+" : "") + " Ladefenster: " : "") + r.win.map(one).join(", ")
             + (more > 0 ? " und " + more + " weitere" : "");
    }
    return one(r);
  }
  function text(r, mine) {
    if (!r || !r.state) return "";
    let s = "Berechnet: " + (ST[r.state] || "?");
    if (r.state === 6 && r.mode === 0) s = "Berechnet: nichts \u2013 der Energiemanager ist aus";
    if (r.state === 4 || r.state === 5) {
      s += " \u00b7 zum Termin etwa " + Math.round(r.soc_at) + " %";
      if (r.slots) s += " \u00b7 Netzladen " + r.grid_kwh.toFixed(1) + " kWh, etwa " + (r.cost_ct / 100).toFixed(2) + " \u20ac"
                      + " \u00b7 " + wins(r, mine);
      else s += " \u00b7 kein Netzladen n\u00f6tig";
      if (r.state === 5) s = "\u26a0 " + s + ". Vor dem Termin liegt zu wenig erlaubte Ladezeit.";
    }
    return s;
  }
  function exec(r) {
    /* F18: abgelaufen, aber das Loeschen wurde vom Speicher abgelehnt -- wird wiederholt. */
    if (r.del_pending) return "Abgelaufen, L\u00f6schen ausstehend (Speichern fehlgeschlagen, wird wiederholt)";
    if (r.exec && EX[r.exec]) return EX[r.exec];
    /* Antwort auf das Anlegen (noch ohne Ausfuehrungsstand): die Betriebsart sagt es. */
    if (r.exec === undefined && r.mode === 0) return EX[1];
    if (r.exec === undefined && r.mode === 1) return EX[2];
    return "";
  }
  function all(r, mine) { const a = text(r, mine), e = exec(r); return a + (a && e ? ". " : "") + (e ? "Ausf\u00fchrung: " + e + "." : ""); }
  async function post(body) {
    const r = await fetch("/api/em/cfg", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
    return r.json();
  }
  let busy = false;
  async function load() {
    if (busy) return;
    try {
      const r = await fetch("/api/em/who");
      const d = await r.json();
      const v = d.rsv || {};
      /* GESPEICHERT entscheidet ueber den Loeschknopf -- auch bei "Aus" und
         "Nur planen". Aeltere Firmware kennt "stored" nicht: dort der Termin. */
      const on = v.stored !== undefined ? !!v.stored : v.until > 0;
      g("rsvOff").hidden = !on;
      if (on) msg.textContent = "Gespeichert: mindestens " + v.soc + " % bis " + v.until_txt + " (Uhr der Anlage). " + all(v, false);
      else if (/^(Angelegt|Gespeichert)/.test(msg.textContent)) msg.textContent = "";
    } catch (e) {}
  }
  g("rsvSet").addEventListener("click", async () => {
    const t = at.value ? Math.floor(new Date(at.value).getTime() / 1000) : 0;
    const p = Math.round(+soc.value);
    if (!t) { msg.textContent = "Bitte Datum und Uhrzeit w\u00e4hlen."; return; }
    if (!(p >= 10 && p <= 100)) { msg.textContent = "Ziel zwischen 10 und 100 %."; return; }
    busy = true; msg.textContent = "\u2026";
    try {
      const d = await post({ rsv_on: 1, rsv_soc: p, rsv_until: t });
      msg.textContent = d.ok === false ? "Abgelehnt: " + (d.err || "?") : "Gespeichert. " + all(d.rsv || {}, true);
      if (d.ok !== false) g("rsvOff").hidden = false;
    } catch (e) { msg.textContent = "Fehler: keine Verbindung"; }
    busy = false;
    setTimeout(load, 12000);
  });
  g("rsvOff").addEventListener("click", async () => {
    busy = true;
    try { const d = await post({ rsv_on: 0 }); msg.textContent = d.ok === false ? "Fehler: " + (d.err || "?") : "Reserve gel\u00f6scht."; }
    catch (e) { msg.textContent = "Fehler: keine Verbindung"; }
    busy = false;
    load();                               /* der Knopf folgt dem gespeicherten Stand */
  });
  load();
  setInterval(() => { if (!document.hidden && box.offsetParent !== null) load(); }, 15000);
})();

/* ---------- 4.3 Zwei Netzzaehler vergleichen ---------- */
(function () {
  const btn = document.getElementById("cmpBtn");
  if (!btn) return;
  const out = document.getElementById("cmpOut"), info = document.getElementById("cmpInfo");
  const e = (t) => String(t).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
  btn.addEventListener("click", async () => {
    info.textContent = "\u2026";
    try {
      const d = await (await fetch("/api/meter/compare", { cache: "no-store" })).json();
      const nm = {};
      (d.meters || []).forEach(m => { nm[m.idx] = m.name || m.ip; });
      const c = (d.meters || []).find(m => m.ctrl), q = (d.meters || []).find(m => m.mqtt_energy);
      info.textContent = "Regelung \u00fcber " + (c ? c.name : "\u2013") + " \u00b7 Energiez\u00e4hler f\u00fcr Home Assistant: "
                         + (q ? q.name : (d.mqtt_energy >= 0 ? "Ger\u00e4t " + d.mqtt_energy : "\u2013"))
                         + (c && q && c.idx !== q.idx ? " (ein anderes Ger\u00e4t!)" : "");
      if (!d.available || !(d.pairs || []).length) {
        out.hidden = false;
        out.textContent = "Kein Vergleich m\u00f6glich: es braucht zwei aktive Netzz\u00e4hler.";
        return;
      }
      let h = "";
      d.pairs.forEach(p => {
        h += "<p style='margin:6px 0 2px;'><b>" + e(nm[p.a]) + "</b> gegen <b>" + e(nm[p.b]) + "</b> \u00b7 " + p.pairs + " Messpaare in "
           + Math.round(p.window_s / 60) + " min \u00b7 Aussetzer " + p.miss_a + " / " + p.miss_b + "</p>"
           + "<table class='em-bc-t'><thead><tr><th></th><th>mittlere Abweichung</th><th>mittlerer Betrag</th><th>Vorzeichen widerspricht</th></tr></thead><tbody>"
           + "<tr><td>Summe</td><td>" + p.diff_w.toFixed(0) + " W</td><td>" + p.absdiff_w.toFixed(0) + " W</td><td>" + p.sign + "\u00d7</td></tr>";
        (p.phase || []).forEach((f, i) => {
          h += "<tr><td>L" + (i + 1) + "</td><td>" + (p.pairs_ph ? f.diff_w.toFixed(0) + " W" : "\u2013") + "</td><td>"
             + (p.pairs_ph ? f.absdiff_w.toFixed(0) + " W" : "\u2013") + "</td><td>" + (p.pairs_ph ? f.sign + "\u00d7" : "\u2013") + "</td></tr>";
        });
        h += "</tbody></table><p class='hint' style='margin:2px 0 0;'>Mittel " + e(nm[p.a]) + " " + p.mean_a_w.toFixed(0) + " W, "
           + e(nm[p.b]) + " " + p.mean_b_w.toFixed(0) + " W. Viele Vorzeichen-Widerspr\u00fcche auf einer Phase deuten auf einen verdreht "
           + "angeschlossenen Wandler, eine gro\u00dfe Abweichung nur einer Phase auf vertauschte Phasen.</p>";
      });
      out.innerHTML = h;
      out.hidden = false;
    } catch (x) { info.textContent = "Fehler: keine Verbindung"; }
  });
})();
