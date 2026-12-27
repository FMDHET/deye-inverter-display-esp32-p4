
/* ---------------- Karten in jedem Reiter: verschieben und einklappen ----------------
 * Jede Karte mit data-sec bekommt oben rechts einen Griff. Gezogen wird per
 * Pointer-Events (Maus und Finger gleich; natives Drag&Drop kennt das iPhone
 * nicht), die Karte wandert vor die erste andere Karte, deren Mitte unter dem
 * Zeiger liegt -- nur andere Karten werden vermessen, so flattert nichts.
 * Pfeiltasten auf dem fokussierten Griff verschieben ebenfalls.
 *
 * Reihenfolge je Reiter, drei Ebenen: die eigene dieses Browsers
 * (localStorage, Zaehler-Tab "deyeSecOrder", sonst "deyeSecOrder:<tab>"),
 * sonst der Standard auf dem Geraet (GET /api/ui/order?tab=...), sonst die
 * eingebaute des Markups. Ein unbekannter Name wird uebergangen, eine neue
 * Karte landet hinter ihrer eingebauten Vorgaengerin (die erste ganz oben).
 *
 * Einklappen: Karten mit <details> klappen wie bisher ueber ihre Kopfzeile,
 * alle anderen ueber ihre h2. Der Zustand, den der Nutzer setzt, bleibt je
 * Karte im Browser ("deyeFold"); was eine Seite selbst auf- oder zuklappt,
 * wird nicht gespeichert. Diese Datei laeuft als letzte, damit der
 * gespeicherte Zustand die Vorgaben der Reiter-Skripte ueberstimmt. */
(function () {
  const GRIP = '<svg viewBox="0 0 14 14" aria-hidden="true"><circle cx="4" cy="3" r="1.4"/><circle cx="10" cy="3" r="1.4"/>'
             + '<circle cx="4" cy="7" r="1.4"/><circle cx="10" cy="7" r="1.4"/><circle cx="4" cy="11" r="1.4"/>'
             + '<circle cx="10" cy="11" r="1.4"/></svg>';
  const FOLD_KEY = "deyeFold";
  function sig(ms) { try { return AbortSignal.timeout(ms); } catch (e) { return undefined; } }
  function folds() {
    try { const v = JSON.parse(localStorage.getItem(FOLD_KEY) || "{}"); return v && typeof v === "object" ? v : {}; }
    catch (e) { return {}; }
  }
  function foldSave(k, closed) {
    const f = folds();
    f[k] = closed ? 1 : 0;
    try { localStorage.setItem(FOLD_KEY, JSON.stringify(f)); } catch (e) {}
  }

  let drag = null, scrollTimer = null;

  document.querySelectorAll("section.tab").forEach(sec => {
    const tab = sec.id.replace(/^tab-/, "");
    const bar = sec.querySelector(".secbar");
    if (!bar) return;
    const box = bar.parentElement;
    const cards = () => Array.from(box.querySelectorAll(":scope > .card[data-sec]"));
    if (!cards().length) return;
    const KEY = tab === "meter" ? "deyeSecOrder" : "deyeSecOrder:" + tab;
    const QS = tab === "meter" ? "" : "tab=" + tab;
    const DEFAULT = cards().map(c => c.dataset.sec);

    function load() {
      try { const v = JSON.parse(localStorage.getItem(KEY) || "null"); return Array.isArray(v) ? v : null; }
      catch (e) { return null; }
    }
    function save() {
      try { localStorage.setItem(KEY, JSON.stringify(cards().map(c => c.dataset.sec))); } catch (e) {}
    }
    function apply(order) {
      const by = {};
      cards().forEach(c => { by[c.dataset.sec] = c; });
      const seq = order.filter(id => by[id]);
      DEFAULT.forEach((id, i) => { if (seq.indexOf(id) < 0) seq.splice(i ? seq.indexOf(DEFAULT[i - 1]) + 1 : 0, 0, id); });
      seq.forEach(id => box.insertBefore(by[id], bar));
    }
    function msg(t) {
      const m = bar.querySelector(".sec-msg");
      m.textContent = t;
      clearTimeout(msg.t);
      msg.t = setTimeout(() => { m.textContent = ""; }, 4000);
    }
    async function deviceOrder() {
      try {
        const r = await fetch("/api/ui/order" + (QS ? "?" + QS : ""), { cache: "no-store", signal: sig(4000) });
        const d = await r.json();
        return d.order ? d.order.split(",").filter(Boolean) : null;
      } catch (e) { return undefined; }   /* undefined = Geraet nicht erreicht */
    }
    const saved = load();
    if (saved) apply(saved);
    else deviceOrder().then(o => { if (o && !load()) apply(o); });

    function place(y) {
      const others = cards().filter(c => c !== drag.card);
      let ref = bar;
      for (const c of others) {
        const r = c.getBoundingClientRect();
        if (y < r.top + r.height / 2) { ref = c; break; }
      }
      if (drag.card.nextElementSibling !== ref) box.insertBefore(drag.card, ref);
    }
    /* Am Rand des Fensters weiterscrollen, solange der Zeiger dort steht. */
    function edgeScroll() {
      clearInterval(scrollTimer);
      scrollTimer = setInterval(() => {
        if (!drag || drag.place !== place) return;
        const y = drag.y, h = window.innerHeight;
        const d = y < 70 ? -Math.ceil((70 - y) / 5) : (y > h - 70 ? Math.ceil((y - h + 70) / 5) : 0);
        if (d) { window.scrollBy(0, d); place(y); }
      }, 16);
    }
    function end() {
      if (!drag) return;
      drag.card.classList.remove("dragging");
      document.body.classList.remove("sorting");
      clearInterval(scrollTimer);
      drag = null;
      save();
    }

    cards().forEach(card => {
      /* Griff */
      const g = document.createElement("button");
      g.type = "button";
      g.className = "sec-grip";
      g.title = "Ziehen zum Verschieben (oder Pfeiltasten)";
      g.setAttribute("aria-label", "Abschnitt verschieben");
      g.innerHTML = GRIP;
      card.appendChild(g);
      g.addEventListener("pointerdown", (e) => {
        if (e.button !== 0) return;
        e.preventDefault();
        g.setPointerCapture(e.pointerId);
        drag = { card: card, id: e.pointerId, y: e.clientY, place: place };
        card.classList.add("dragging");
        document.body.classList.add("sorting");
        edgeScroll();
      });
      g.addEventListener("pointermove", (e) => {
        if (!drag || e.pointerId !== drag.id) return;
        drag.y = e.clientY;
        place(e.clientY);
      });
      g.addEventListener("pointerup", end);
      g.addEventListener("pointercancel", end);
      g.addEventListener("lostpointercapture", end);
      g.addEventListener("keydown", (e) => {
        if (e.key !== "ArrowUp" && e.key !== "ArrowDown") return;
        e.preventDefault();
        const list = cards(), i = list.indexOf(card);
        if (e.key === "ArrowUp" && i > 0) box.insertBefore(card, list[i - 1]);
        else if (e.key === "ArrowDown" && i < list.length - 1) box.insertBefore(card, list[i + 1].nextElementSibling);
        else return;
        save();
        g.focus();
        card.scrollIntoView({ block: "nearest" });
      });

      /* Einklappen */
      const k = tab + ":" + card.dataset.sec, st = folds()[k];
      const det = card.querySelector(":scope > details");
      if (det) {
        if (st === 1) det.open = false; else if (st === 0) det.open = true;
        const sum = det.querySelector(":scope > summary");
        if (sum) sum.addEventListener("click", () => setTimeout(() => foldSave(k, !det.open), 0));
        return;
      }
      const h = card.querySelector(":scope > h2");
      if (!h) return;                  /* ohne Ueberschrift nichts zum Einklappen */
      card.classList.add("foldable");
      h.tabIndex = 0;
      h.setAttribute("role", "button");
      const set = (closed) => { card.classList.toggle("folded", closed); h.setAttribute("aria-expanded", String(!closed)); };
      set(st === 1);
      const tog = () => { const c = !card.classList.contains("folded"); set(c); foldSave(k, c); };
      h.addEventListener("click", tog);
      h.addEventListener("keydown", (e) => { if (e.key === "Enter" || e.key === " ") { e.preventDefault(); tog(); } });
    });

    /* Als Standard: aufs Geraet, und dieser Browser folgt danach wieder dem
     * Standard (sein eigener Eintrag waere ja identisch). */
    bar.querySelector('[data-act="save"]').addEventListener("click", async () => {
      const order = cards().map(c => c.dataset.sec).join(",");
      try {
        const r = await fetch("/api/ui/order?o=" + order + (QS ? "&" + QS : ""), { method: "POST", signal: sig(4000) });
        const d = await r.json();
        if (!d.ok) throw new Error(d.err || "abgelehnt");
        try { localStorage.removeItem(KEY); } catch (e) {}
        msg("als Standard gespeichert");
      } catch (e) { msg("nicht gespeichert: " + (e.message || "keine Verbindung")); }
    });
    bar.querySelector('[data-act="reset"]').addEventListener("click", async () => {
      try { localStorage.removeItem(KEY); } catch (e) {}
      const o = await deviceOrder();
      if (o === undefined) { msg("Gerät nicht erreicht"); return; }
      apply(o || DEFAULT);
      msg(o ? "Standardreihenfolge" : "kein Standard gespeichert – Werksreihenfolge");
    });
    bar.querySelector('[data-act="factory"]').addEventListener("click", () => {
      apply(DEFAULT);
      save();          /* bleibt die eigene Reihenfolge dieses Browsers */
      msg("Werksreihenfolge");
    });
  });
})();
