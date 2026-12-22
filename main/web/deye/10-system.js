
/* ---------------- System & Update ---------------- */
(function () {
  var S = document.getElementById("sysStatus");
  function set(t, bad) { S.textContent = t; S.style.color = bad ? "var(--err)" : ""; }
  var curBuild = null;   /* zuletzt gesehener Build, um nach dem OTA den Wechsel zu erkennen */
  var busy = false;
  function setBusy(b) {
    busy = b;
    ["btnFw", "btnFs", "btnRollback", "btnReboot"].forEach(function (id) {
      document.getElementById(id).disabled = b;
    });
  }

  function fmtUptime(s) {
    s = s | 0;
    var d = (s / 86400) | 0; s -= d * 86400;
    var h = (s / 3600)  | 0; s -= h * 3600;
    var m = (s / 60)    | 0; var sec = s - m * 60;
    var p = function (n) { return (n < 10 ? "0" : "") + n; };
    return d + " T  " + p(h) + ":" + p(m) + ":" + p(sec);
  }


  /* ---------------- Laufzeit: eine Uhr fuer beide Anzeigen ----------------
   * Die Laufzeit stand vorher still: sie wurde nur beim Laden der Seite und
   * beim Oeffnen dieses Tabs geholt. Eine Zahl, die "Laufzeit" heisst und sich
   * nicht bewegt, ist im besten Fall nutzlos und im schlechteren falsch.
   *
   * Jetzt zaehlt sie lokal weiter und gleicht sich nur alle UPT_SYNC_MS am
   * Geraet ab -- der :80-Server hat vier Sockets, die sich Zaehler-Tab,
   * Spiegel und Bruecke teilen, also wird hier nicht jede Sekunde gefragt.
   *
   * Lokal weiterzaehlen heisst aber: zwischen zwei Abgleichen ist die Zahl
   * gerechnet, nicht gemessen. Zwei Faelle muss sie deshalb zugeben koennen --
   * das Geraet antwortet nicht mehr (dann ist sie geraten), und es ist neu
   * gestartet (dann war sie falsch). */
  var UPT_SYNC_MS  = 30000;
  var uptBase = null;   /* Laufzeit (s) beim letzten Abgleich   */
  var uptAt   = 0;      /* Date.now() dieses Abgleichs          */
  var uptMiss = 0;      /* Abgleiche in Folge ohne Antwort      */
  var uptBoot = 0;      /* Date.now() einer erkannten Neustart-Meldung */

  function uptNow() {
    if (uptBase == null) return null;
    return uptBase + Math.floor((Date.now() - uptAt) / 1000);
  }

  function uptRender() {
    var el = [document.getElementById("hubUpt"), document.getElementById("sUpt")];
    var s = uptNow();
    var txt, stale = uptMiss >= 2, boot = uptBoot && (Date.now() - uptBoot) < 60000;
    if (s == null)      txt = "…";
    else if (stale)     txt = fmtUptime(s) + " (?)";
    else                txt = fmtUptime(s);
    for (var i = 0; i < el.length; i++) {
      if (!el[i]) continue;
      el[i].textContent = txt;
      el[i].classList.toggle("stale", !!stale);
      el[i].classList.toggle("restarted", !!boot);
      el[i].title = stale
        ? "Geraet antwortet nicht — weitergezaehlt, nicht gemessen"
        : (boot ? "Das Geraet wurde gerade neu gestartet"
                : "Laufzeit seit dem letzten Neustart");
    }
  }

  /* Uhr aus einer /ota-Antwort nachziehen. Wird auch von sysLoadInfo()
   * aufgerufen, damit ein Tabwechsel gratis ein Abgleich ist. */
  window.uptSync = function (uptime) {
    if (uptime == null) { uptMiss++; uptRender(); return; }
    var was = uptNow();
    /* Rueckwaerts heisst Neustart -- die einzige Erklaerung dafuer, dass ein
     * Geraet weniger lange laeuft als eben noch. Toleranz, weil der lokale
     * Zaehler um eine Sekunde vorauslaufen kann. Nicht hervorgehoben wird ein
     * Neustart, den man auf dieser Seite selbst ausgeloest hat (busy): eine
     * rote Warnung fuer das, was man gerade angeklickt hat, erzieht dazu, rote
     * Warnungen zu ignorieren. */
    if (was != null && uptime + 5 < was && !busy) uptBoot = Date.now();
    uptBase = uptime; uptAt = Date.now(); uptMiss = 0;
    uptRender();
  };

  setInterval(uptRender, 1000);
  setInterval(function () {
    /* Waehrend eines laufenden Updates nicht dazwischenfunken: der Upload
     * teilt sich die vier Sockets des :80-Servers, und den Neustart danach
     * verfolgt ohnehin waitBack(). */
    if (busy) return;
    fetch("/ota", { cache: "no-store" })
      .then(function (r) { return r.json(); })
      .then(function (j) { window.uptSync(j.uptime); })
      .catch(function () { window.uptSync(null); });
  }, UPT_SYNC_MS);

  window.sysLoadInfo = function () {
    fetch("/ota", { cache: "no-store" }).then(function (r) { return r.json(); }).then(function (j) {
      var v = j.version + " (#" + j.build + ")";
      curBuild = j.build;
      if (j.nvs === "degraded")
        set("Einstellungsspeicher nicht lesbar (" + (j.nvs_reason || "?") + ") \u2013 Ger\u00e4t l\u00e4uft mit Standardwerten, keine Automatik. Weiter unter /recovery.", true);
      document.getElementById("sVer").textContent = v;
      document.getElementById("hubVer").textContent = v;
      document.getElementById("sFs").textContent  = "#" + j.fs_build;
      document.getElementById("sRun").textContent = j.running;
      document.getElementById("sTgt").textContent = j.target_slot;
      window.uptSync(j.uptime);      /* setzt beide Anzeigen, siehe oben */
      /* Absturzursachen hervorheben: SW ist unser eigener Neustart nach einem
       * Update, POWERON/EXT sind harmlos -- alles andere ist ein Befund. */
      var rst = j.reset || "-";
      var bad = ["PANIC", "INT_WDT", "TASK_WDT", "WDT", "BROWNOUT"].indexOf(rst) >= 0;
      var er  = document.getElementById("sRst");
      er.textContent = rst;
      er.style.color = bad ? "var(--err)" : "";
      document.getElementById("sHeap").textContent = (j.heap != null)
        ? (Math.round(j.heap / 1024) + " kB (Minimum seit Start: "
           + Math.round(j.heap_min / 1024) + " kB)")
        : "-";
      document.getElementById("sMac").textContent = j.mac;
      document.getElementById("sIdf").textContent = j.idf;
    }).catch(function () { if (!busy) set("Geraet nicht erreichbar.", true); });
  };

  /* Nach einem Firmware-OTA startet das Geraet neu und braucht mit WLAN ueber
   * den C6 gut 10-20 s. Ein fester 4-s-Timer meldete deshalb nach JEDEM
   * erfolgreichen Update "nicht erreichbar". Stattdessen /ota pollen, bis es
   * antwortet, und dann sagen, ob der Build tatsaechlich gewechselt hat --
   * bei PANIC hat der Rollback gegriffen und das alte Image laeuft weiter. */
  function waitBack(oldBuild, tries) {
    fetch("/ota", { cache: "no-store" }).then(function (r) { return r.json(); }).then(function (j) {
      window.sysLoadInfo();
      setBusy(false);
      if (j.build !== oldBuild) {
        set("Neustart fertig: Build #" + oldBuild + " \u2192 #" + j.build + " auf " + j.running +
            " (Neustartgrund " + j.reset + ")");
      } else {
        set("Geraet ist wieder da, laeuft aber noch Build #" + j.build + " -- Neustartgrund " + j.reset +
            ". Bei PANIC hat der Rollback gegriffen: Update einfach noch einmal senden.", true);
      }
    }).catch(function () {
      if (tries <= 0) { setBusy(false); set("Geraet meldet sich nach 90 s nicht. Seite neu laden oder Recovery-Seite pruefen.", true); return; }
      set("Geraet startet neu \u2026 warte auf Antwort (" + tries + ")");
      setTimeout(function () { waitBack(oldBuild, tries - 1); }, 3000);
    });
  }

  function flash(inputId, url, barId) {
    if (busy) return;
    var f = document.getElementById(inputId).files[0];
    if (!f) { set("Bitte zuerst eine Datei waehlen."); return; }
    var isFw = (url === "/ota");
    /* /ota/fs nimmt jede Datei, die in die Partition passt -- ein Firmware-Abbild
     * dort loescht das Dateisystem und schreibt Muell. Beim Namen nachfragen. */
    if ((isFw && /storage|spiffs/i.test(f.name)) || (!isFw && /firmware|deye_display/i.test(f.name))) {
      if (!confirm("Der Dateiname \u201e" + f.name + "\u201c passt nicht zum Ziel (" +
                   (isFw ? "Firmware" : "Dateisystem") + "). Trotzdem flashen?")) return;
    }
    var bar = document.getElementById(barId), fill = bar.firstElementChild;
    bar.style.display = "block"; fill.style.width = "0";
    set("Lade " + f.name + " (" + Math.round(f.size / 1024) + " KB) hoch \u2026");
    setBusy(true);
    var xhr = new XMLHttpRequest();
    xhr.open("POST", url, true);
    xhr.upload.onprogress = function (e) {
      if (!e.lengthComputable) return;
      fill.style.width = (e.loaded / e.total * 100) + "%";
      if (e.loaded === e.total) set("Hochgeladen \u2013 Geraet prueft und schreibt \u2026");
    };
    xhr.onload = function () {
      if (xhr.status >= 400) {
        fill.style.width = "0"; setBusy(false);
        set("Fehler (HTTP " + xhr.status + "): " + xhr.responseText +
            (xhr.status === 409 ? " \u2013 Reparatur und R\u00fcckweg unter /recovery" : ""), true);
        return;
      }
      set(xhr.responseText || ("Fertig (HTTP " + xhr.status + ")"));
      if (isFw) setTimeout(function () { waitBack(curBuild, 30); }, 3000);
      else { setBusy(false); window.sysLoadInfo(); }
    };
    xhr.onerror = function () {
      set("Verbindung getrennt \u2013 das Geraet startet vermutlich neu \u2026");
      if (isFw) setTimeout(function () { waitBack(curBuild, 30); }, 3000); else setBusy(false);
    };
    xhr.setRequestHeader("Content-Type", "application/octet-stream");
    xhr.send(f);
  }

  function act(url, msg) {
    if (busy || !confirm(msg)) return;
    set("\u2026");
    setBusy(true);
    fetch(url, { method: "POST" }).then(function (r) { return r.text(); })
      .then(function (t) { set(t); setTimeout(function () { waitBack(curBuild, 30); }, 3000); })
      .catch(function () { set("Befehl gesendet, Geraet startet neu \u2026"); setTimeout(function () { waitBack(curBuild, 30); }, 3000); });
  }

  document.getElementById("btnFw").addEventListener("click", function () { flash("fwFile", "/ota", "fwBar"); });
  document.getElementById("btnFs").addEventListener("click", function () { flash("fsFile", "/ota/fs", "fsBar"); });
  document.getElementById("btnRollback").addEventListener("click", function () { act("/ota/rollback", "Auf vorigen Slot wechseln und neu starten?"); });
  document.getElementById("btnReboot").addEventListener("click", function () { act("/ota/reboot", "Neu starten?"); });

  window.sysLoadInfo();
})();
