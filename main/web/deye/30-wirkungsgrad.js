
/* ---------------- Wirkungsgrad nach Leistung + Leistungsdurchlauf ----------------
 * /api/deye/eff/curve liefert je Leistungsstufe [in_Wh, out_Wh, Sekunden] fuer
 * Entladen (in = Batt+PV, out = AC) und Laden (in = AC, out = Batt+PV), die
 * Untergrenzen der Stufen in "lo", den Leerlauf (Batterie speist nur den
 * Eigenverbrauch) und den Durchlauf mit Mittelwerten je Stufe. Modell und
 * Gegenprobe rechnet die Seite, die Firmware zaehlt nur.
 *
 * Abgefragt wird aus dem Poll des Zaehler-Tabs heraus (window.effCurvePoll),
 * nicht daneben: der :80-Server hat vier Sockets. Alle 15 s, waehrend eines
 * Durchlaufs alle 3 s. */
(function () {
  const $ = (id) => document.getElementById(id);
  const NS = "http://www.w3.org/2000/svg";
  /* Eine Durchlaufstufe von 30 s bringt ihrer Leistungsstufe ~20 s Messzeit
   * (zehn Runden) -- die muss sie zeigen und ins Modell geben koennen. Das
   * Modell gewichtet ohnehin nach Messzeit. */
  const MIN_S  = 10;        /* darunter wird eine Stufe nicht gezeigt          */
  const SURE_S = 300;       /* ab 5 min Messzeit voll deckend, darunter blass  */
  const FIT_S  = 10;        /* in das Modell gehen Stufen ab 10 s ein          */
  const SER = {
    dis: { name: "Entladen", col: "var(--s1)" },
    chg: { name: "Laden",    col: "var(--s2)" },
  };
  const MODE_DIS = 2, MODE_CHG = 1;       /* deye_mode_t */
  const ST_DONE = 3, ST_SKIP = 4;         /* eff_sweep_step_state_t */

  function sig(ms) { try { return AbortSignal.timeout(ms); } catch (e) { return undefined; } }
  function n(x, d) {
    if (x == null || !isFinite(x)) return "–";
    const s = x.toFixed(d || 0);
    return /^-0(\.0+)?$/.test(s) ? s.slice(1) : s;
  }
  function pct(eta, d) { return n(100 * eta, d === undefined ? 1 : d) + " %"; }
  function kw(w) {
    if (!isFinite(w)) return "–";
    return Math.abs(w) < 1000 ? n(w) + " W" : n(w / 1000, Math.abs(w) < 9950 ? 1 : 0) + " kW";
  }
  function range(lo, hi) {
    return hi ? kw(lo).replace(/ k?W$/, "") + "–" + kw(hi) : "ab " + kw(lo);
  }
  function dur(s) {
    s = Math.round(s);
    if (s < 600) return Math.floor(s / 60) + ":" + String(s % 60).padStart(2, "0") + " min";
    if (s < 3600) return Math.round(s / 60) + " min";
    const h = Math.floor(s / 3600), m = Math.floor(s / 60) % 60;
    return h + " h " + m + " min";
  }

  /* ---------- Stufen -> Punkte ---------- */
  function points(d, key) {
    const out = [];
    d[key].forEach((b, i) => {
      const win = b[0], wout = b[1], s = b[2];
      if (s < MIN_S || win <= 0) return;
      const pin = win * 3600 / s, pout = wout * 3600 / s;
      out.push({ key: key, i: i, p: key === "dis" ? pout : pin, eta: wout / win,
                 s: s, loss: pin - pout, lo: d.lo[i], hi: d.lo[i + 1] });
    });
    return out;
  }

  /* ---------- Verlustmodell: Verlust(P) = a + b·P + c·P² ----------
   * Gewichtete kleinste Quadrate ueber die Stufen (Gewicht = Messzeit, ab
   * einer Stunde gedeckelt, damit eine Dauerstufe nicht alles bestimmt).
   * Physikalisch sind a (Eigenverbrauch) und c (Leitungsverluste, I²R)
   * nicht negativ; faellt einer negativ aus, wird ohne ihn neu gerechnet.
   * P in kW, damit die Normalgleichungen gut konditioniert bleiben. */
  function solve(A, y) {            /* Gauss mit Pivotsuche, A n×n */
    const m = A.length, M = A.map((r, i) => r.concat([y[i]]));
    for (let c = 0; c < m; c++) {
      let piv = c;
      for (let r = c + 1; r < m; r++) if (Math.abs(M[r][c]) > Math.abs(M[piv][c])) piv = r;
      if (Math.abs(M[piv][c]) < 1e-12) return null;
      [M[c], M[piv]] = [M[piv], M[c]];
      for (let r = 0; r < m; r++) if (r !== c) {
        const f = M[r][c] / M[c][c];
        for (let k = c; k <= m; k++) M[r][k] -= f * M[c][k];
      }
    }
    return M.map((r, i) => r[m] / r[i]);
  }
  function wls(pts, terms) {        /* terms: Teilmenge von [0,1,2] */
    const A = terms.map(() => terms.map(() => 0)), y = terms.map(() => 0);
    pts.forEach(q => {
      const w = Math.min(q.s, 3600), x = q.p / 1000, l = q.loss / 1000;
      const f = terms.map(t => Math.pow(x, t));
      for (let i = 0; i < f.length; i++) {
        y[i] += w * f[i] * l;
        for (let j = 0; j < f.length; j++) A[i][j] += w * f[i] * f[j];
      }
    });
    const c = solve(A, y);
    if (!c) return null;
    const out = [0, 0, 0];
    terms.forEach((t, i) => { out[t] = c[i] * 1000; });   /* zurueck in W */
    return out;                    /* Verlust[W] = out0 + out1·x + out2·x², x = P/kW */
  }
  function fit(pts, key) {
    const use = pts.filter(q => q.s >= FIT_S && q.p > 0);
    if (use.length < 3) return null;
    const ps = use.map(q => q.p), pmin = Math.min.apply(null, ps), pmax = Math.max.apply(null, ps);
    if (pmax / pmin < 3) return null;      /* zu schmaler Bereich fuer drei Parameter */
    let k = wls(use, [0, 1, 2]);
    if (k && k[2] < 0) { k = wls(use, [0, 1]); }
    if (k && k[0] < 0) { k = wls(use, k[2] > 0 ? [1, 2] : [1]); }
    if (!k || k[0] < 0 || k[2] < 0) return null;
    return mk(k, key, pmin, pmax);
  }
  /* k in Einheiten von x = P/kW: Verlust[W] = k0 + k1·x + k2·x² */
  function mk(k, key, pmin, pmax) {
    const loss = (p) => { const x = p / 1000; return k[0] + k[1] * x + k[2] * x * x; };
    const eta = key === "dis" ? (p) => p / (p + loss(p)) : (p) => (p - loss(p)) / p;
    let pbest;
    if (k[0] > 0 && k[2] > 0) pbest = 1000 * Math.sqrt(k[0] / k[2]);
    else pbest = k[2] > 0 ? pmin : pmax;
    pbest = Math.min(pmax, Math.max(pmin, pbest));
    const best = eta(pbest);
    /* Bereich, in dem das Modell hoechstens 0,5 Punkte unter dem Maximum liegt */
    let lo = null, hi = null;
    for (let t = 0; t <= 200; t++) {
      const p = pmin * Math.pow(pmax / pmin, t / 200);
      if (eta(p) >= best - 0.005) { if (lo === null) lo = p; hi = p; }
    }
    return { k: k, eta: eta, loss: loss, pbest: pbest, best: best, lo: lo, hi: hi,
             pmin: pmin, pmax: pmax, idle: k[0] };
  }

  /* ---------- Gegenprobe mit dem Netzzaehler ----------
   * Zwischen zwei Stufen springt die AC-Leistung des Deye um Kilowatt, der
   * Hausverbrauch kaum. Der Eltako-Netzzaehler (geeicht, unabhaengig) misst
   * also Netz = Haus − g · AC_Deye. Die Steigung der Ausgleichsgeraden ueber
   * alle Stufen ist −g: g > 1 heisst, der Deye meldet weniger AC-Leistung,
   * als wirklich fliesst. Seine Batterieseite laesst sich so nicht pruefen. */
  function gain(steps) {
    const u = steps.filter(s => s.st === ST_DONE && s.ng >= 5);
    if (u.length < 3) return null;
    const xs = u.map(s => s.acg), ys = u.map(s => s.grid);
    const N = u.length, mx = xs.reduce((a, b) => a + b, 0) / N, my = ys.reduce((a, b) => a + b, 0) / N;
    let sxx = 0, sxy = 0;
    for (let i = 0; i < N; i++) { sxx += (xs[i] - mx) ** 2; sxy += (xs[i] - mx) * (ys[i] - my); }
    if (Math.max.apply(null, xs) - Math.min.apply(null, xs) < 2000 || sxx <= 0) return null;
    const m = sxy / sxx, b = my - m * mx;
    let ssr = 0;
    for (let i = 0; i < N; i++) ssr += (ys[i] - (b + m * xs[i])) ** 2;
    const se = N > 2 ? Math.sqrt(ssr / (N - 2) / sxx) : NaN;
    const pv = u.some(s => s.pv > 100);
    return { g: -m, se: se, n: N, house: b, rms: Math.sqrt(ssr / N), pv: pv };
  }
  /* Wirkungsgrad mit der gegengeprueften AC-Seite: beim Entladen ist AC der
   * Ausgang (η·g), beim Laden der Eingang (η/g). */
  function corr(eta, key, g) { return g ? (key === "dis" ? eta * g.g : eta / g.g) : NaN; }

  /* ---------- Diagramm ---------- */
  let tip = null;
  function el(tag, attrs, parent) {
    const e = document.createElementNS(NS, tag);
    for (const k in attrs) e.setAttribute(k, attrs[k]);
    if (parent) parent.appendChild(e);
    return e;
  }
  function draw(sets, models, sweepPts) {
    const box = $("cvChart");
    const all = sets.dis.concat(sets.chg);
    if (!all.length && !sweepPts.length) {
      box.innerHTML = '<div class="cv-empty">Noch keine Stufe mit mindestens 10 s Messzeit.</div>';
      return;
    }
    const W = Math.max(280, box.clientWidth || 600), narrow = W < 500;
    const H = narrow ? 220 : 280, L = 40, R = narrow ? 58 : 70, T = 10, B = 28;
    const pw = W - L - R, ph = H - T - B;
    const X0 = Math.log10(50), X1 = Math.log10(22000);
    const x = (p) => L + (Math.log10(Math.max(50, Math.min(22000, p))) - X0) / (X1 - X0) * pw;

    const etas = all.map(q => q.eta).concat(sweepPts.map(q => q.eta));
    let y0 = Math.floor(Math.min.apply(null, etas) * 100 - 1), y1 = Math.ceil(Math.max.apply(null, etas) * 100 + 0.5);
    y0 = Math.max(0, y0); y1 = Math.min(105, Math.max(y1, y0 + 4));
    const span = y1 - y0, step = span <= 6 ? 1 : (span <= 12 ? 2 : (span <= 30 ? 5 : 10));
    y0 = Math.floor(y0 / step) * step; y1 = Math.ceil(y1 / step) * step;
    const y = (e) => T + (1 - (e * 100 - y0) / (y1 - y0)) * ph;

    box.innerHTML = "";
    const svg = el("svg", { viewBox: "0 0 " + W + " " + H, height: H }, box);
    /* Die y-Achse folgt den Messpunkten. Das Verlustmodell faellt bei kleiner
     * Leistung oft weit darunter (Laden: bis unter 0 %) und lief dann ueber
     * Achse und Text darunter -- Kurven und Linien werden auf die
     * Zeichenflaeche beschnitten (etwas Luft fuer die Strichbreite). */
    const clip = el("clipPath", { id: "cvClip" }, el("defs", {}, svg));
    el("rect", { x: L, y: T - 3, width: pw + 3, height: ph + 3 }, clip);
    const grid = el("g", {}, svg);
    for (let v = y0; v <= y1 + 1e-9; v += step) {
      el("line", { x1: L, x2: L + pw, y1: y(v / 100), y2: y(v / 100), stroke: "var(--bd)", "stroke-width": 1 }, grid);
      el("text", { x: L - 6, y: y(v / 100) + 4, "text-anchor": "end" }, grid).textContent = v + (v === y1 ? " %" : "");
    }
    const xt = narrow ? [100, 500, 1000, 5000, 20000] : [100, 200, 500, 1000, 2000, 5000, 10000, 20000];
    xt.forEach(p => {
      el("line", { x1: x(p), x2: x(p), y1: T + ph, y2: T + ph + 4, stroke: "var(--bdi)", "stroke-width": 1 }, grid);
      el("text", { x: x(p), y: T + ph + 16, "text-anchor": "middle" }, grid).textContent =
        p < 1000 ? (p / 1000).toFixed(1) : String(p / 1000);
    });
    el("text", { x: L + pw, y: T + ph + 27, "text-anchor": "end" }, grid).textContent = "AC-Leistung [kW]";
    el("line", { x1: L, x2: L + pw, y1: T + ph, y2: T + ph, stroke: "var(--bdi)", "stroke-width": 1 }, grid);

    const ends = [];
    ["dis", "chg"].forEach(key => {
      const col = SER[key].col, pts = sets[key].slice().sort((a, b) => a.p - b.p), m = models[key];
      if (m) {   /* Modell: duenn, gestrichelt, nur ueber den gemessenen Bereich */
        let d = "";
        for (let t = 0; t <= 60; t++) {
          const p = m.pmin * Math.pow(m.pmax / m.pmin, t / 60);
          d += (t ? "L" : "M") + x(p).toFixed(1) + "," + y(m.eta(p)).toFixed(1);
        }
        el("path", { d: d, fill: "none", stroke: col, "stroke-width": 1.5, "stroke-dasharray": "4 3",
                     opacity: 0.75, "clip-path": "url(#cvClip)" }, svg);
      }
      if (pts.length > 1) {
        el("path", { d: pts.map((q, i) => (i ? "L" : "M") + x(q.p).toFixed(1) + "," + y(q.eta).toFixed(1)).join(""),
                     fill: "none", stroke: col, "stroke-width": 2, "stroke-linejoin": "round",
                     "stroke-linecap": "round", opacity: 0.55, "clip-path": "url(#cvClip)" }, svg);
      }
      pts.forEach(q => {
        el("circle", { cx: x(q.p), cy: y(q.eta), r: 4, fill: col, stroke: "var(--tbg)", "stroke-width": 2,
                       opacity: q.s >= SURE_S ? 1 : 0.4 }, svg);
      });
      if (pts.length) { const q = pts[pts.length - 1]; ends.push({ key: key, x: x(q.p), y: y(q.eta) }); }
    });
    sweepPts.forEach(q => {
      el("circle", { cx: x(q.p), cy: y(q.eta), r: 5, fill: "var(--tbg)", stroke: SER[q.key].col, "stroke-width": 2 }, svg);
    });
    /* Beschriftung am Linienende, in Textfarbe; zu nah beieinander -> auseinander */
    if (ends.length === 2 && Math.abs(ends[0].y - ends[1].y) < 14) {
      const up = ends[0].y <= ends[1].y ? 0 : 1, mid = (ends[0].y + ends[1].y) / 2;
      ends[up].y = mid - 7; ends[1 - up].y = mid + 7;
    }
    ends.forEach(e => {
      el("text", { x: Math.min(e.x + 8, L + pw + 6), y: e.y + 4, class: "lab" }, svg).textContent = SER[e.key].name;
    });

    /* Hover/Tippen: Trefferflaeche groesser als der Punkt */
    tip = document.createElement("div");
    tip.className = "cv-tip";
    box.appendChild(tip);
    const hits = el("g", {}, svg);
    const show = (q, cx, cy) => {
      const head = q.sweep ? "Durchlauf · " + SER[q.key].name + " " + kw(q.t)
                           : SER[q.key].name + " · " + range(q.lo, q.hi);
      const body = q.sweep
        ? "η " + pct(q.eta) + ' <span class="m">· Ø ' + kw(q.p) + " · " + q.n + " Runden</span>"
        : "η " + pct(q.eta) + ' <span class="m">· Ø ' + kw(q.p) + " · " + dur(q.s) + " gemessen</span>"
          + '<br><span class="m">Verlust ' + n(q.loss) + " W</span>";
      tip.innerHTML = '<span class="k" style="background:' + SER[q.key].col + '"></span>' + head + "<br>" + body;
      tip.style.display = "block";
      const bw = box.clientWidth, tw = tip.offsetWidth;
      tip.style.left = Math.max(0, Math.min(bw - tw, cx / W * bw - tw / 2)) + "px";
      tip.style.top = Math.max(0, cy / W * bw - tip.offsetHeight - 12) + "px";
    };
    const hide = () => { tip.style.display = "none"; };
    all.concat(sweepPts).forEach(q => {
      const cx = x(q.p), cy = y(q.eta);
      const h = el("circle", { cx: cx, cy: cy, r: 11, fill: "transparent", style: "cursor:pointer" }, hits);
      h.addEventListener("pointerenter", () => show(q, cx, cy));
      h.addEventListener("pointerleave", hide);
      h.addEventListener("pointerdown", (ev) => { ev.stopPropagation(); show(q, cx, cy); });
    });
    svg.addEventListener("pointerdown", hide);
  }

  /* ---------- Text, Tabelle ---------- */
  function summaryLine(key, m, pts, g) {
    const nm = SER[key].name;
    if (m) {
      let s = nm + ": am besten um <b>" + kw(m.pbest) + "</b> (" + pct(m.best) + ")";
      if (m.pbest >= m.pmax * 0.98) s = nm + ": steigt bis zum Ende des Gemessenen, <b>" + kw(m.pmax) + "</b> (" + pct(m.best) + ")";
      else if (m.pbest <= m.pmin * 1.02) s = nm + ": am besten bei der kleinsten gemessenen Leistung, <b>" + kw(m.pmin) + "</b> (" + pct(m.best) + ")";
      if (m.lo !== null && m.hi > m.lo * 1.05)
        s += '<span class="det">, ±0,5 Punkte: ' + kw(m.lo) + " bis " + kw(m.hi) + "</span>";
      if (g) s += '<span class="det">; gegengeprüft ' + pct(corr(m.best, key, g)) + "</span>";
      return s;
    }
    const sure = pts.filter(q => q.s >= SURE_S);
    if (sure.length) {
      const b = sure.reduce((a, q) => q.eta > a.eta ? q : a);
      return nm + ": bisher am besten " + range(b.lo, b.hi) + " (" + pct(b.eta) + ") – für ein Modell fehlen noch Stufen";
    }
    return nm + ": noch zu wenig gemessen";
  }

  function renderCurve(d) {
    const sets = { dis: points(d, "dis"), chg: points(d, "chg") };
    const g = gain(d.sweep.steps || []);
    const models = { dis: fit(sets.dis, "dis"), chg: fit(sets.chg, "chg") };
    const sweepPts = (d.sweep.steps || []).filter(s => s.st === ST_DONE && s.n >= 3 && s.in > 0).map(s => ({
      sweep: true, key: s.m === MODE_DIS ? "dis" : "chg", t: s.t, n: s.n,
      p: s.m === MODE_DIS ? s.out : s.in, eta: s.out / s.in,
    }));
    draw(sets, models, sweepPts);

    const lines = [summaryLine("dis", models.dis, sets.dis, g), summaryLine("chg", models.chg, sets.chg, g)];
    const idle = d.idle;
    if (idle && idle[2] >= 300) lines.push("Eigenverbrauch ohne Abgabe: <b>≈ " + n(idle[0] * 3600 / idle[2]) + " W</b>");
    else if (models.dis && models.dis.idle > 0) lines.push("fester Verlustanteil laut Modell: ≈ " + n(models.dis.idle) + " W");
    $("cvSummary").innerHTML = lines.join("<br>");
    /* Kopfzeile fuer den zugeklappten Zustand: nur die Bestwerte */
    const best = ["dis", "chg"].filter(k => models[k]).map(k => SER[k].name + " am besten um " + kw(models[k].pbest));
    $("cvSum").textContent = best.join(" · ");

    let h = "";
    for (let i = 0; i < d.lo.length; i++) {
      const a = d.dis[i], b = d.chg[i];
      if (a[2] < MIN_S && b[2] < MIN_S) continue;
      const cell = (x) => x[2] >= MIN_S && x[0] > 0 ? "<td>" + pct(x[1] / x[0]) + "</td><td>" + dur(x[2]) + "</td>"
                                                     : "<td>–</td><td>" + (x[2] ? dur(x[2]) : "–") + "</td>";
      h += "<tr><td>" + range(d.lo[i], d.lo[i + 1]) + "</td>" + cell(a) + cell(b) + "</tr>";
    }
    if (idle && idle[2] > 0)
      h += '<tr><td>Leerlauf (&lt; ' + n(d.idle_w) + " W)</td><td>" + n(idle[0] * 3600 / Math.max(1, idle[2]))
         + " W Verbrauch</td><td>" + dur(idle[2]) + "</td><td></td><td></td></tr>";
    $("cvBody").innerHTML = h || '<tr><td colspan="5" class="hint">noch nichts gemessen</td></tr>';
    $("cvInfo").textContent = (d.start ? "sammelt seit " + new Date(d.start * 1000).toLocaleDateString("de-DE") : "")
      + (d.nvs_free ? " · NVS frei: " + d.nvs_free + " Einträge" : "");
    return g;
  }

  /* ---------- Durchlauf ---------- */
  let formTouched = false;
  function renderSweep(sw, g) {
    const running = sw.state === 1;
    const st = $("swState"), steps = sw.steps || [];
    const cur = steps[sw.cur];
    if (sw.state === 0) { st.textContent = "Durchlauf noch nicht gelaufen"; st.className = "pill"; }
    else if (running) {
      st.textContent = sw.paused ? "Pause im Normalbetrieb vor dem Richtungswechsel"
        : (cur ? "Stufe " + (sw.cur + 1) + "/" + sw.n + ": " + SER[cur.m === MODE_DIS ? "dis" : "chg"].name
                 + " " + kw(cur.t) + " · " + (sw.step_s < sw.settle ? "schwingt ein" : "misst") : "läuft");
      st.className = "pill hot";
    } else if (sw.state === 2) { st.textContent = "Durchlauf fertig"; st.className = "pill ok"; }
    else { st.textContent = "Durchlauf abgebrochen: " + sw.why; st.className = "pill bad"; }

    $("swSum").textContent = sw.state === 0 ? "" : st.textContent;
    $("swInfo").textContent = sw.state === 0 ? "" :
      (running ? "noch ca. " + dur(sw.left) + " · " : "")
      + "läuft seit " + dur(sw.elapsed) + " · " + sw.writes + " Registerschreibvorgänge im Deye";
    $("swProg").hidden = !running;
    if (running) $("swProg").firstElementChild.style.width =
      Math.min(100, 100 * sw.elapsed / Math.max(1, sw.elapsed + sw.left)) + "%";

    $("btnSwStart").disabled = running;
    $("btnSwStop").disabled = !running;
    ["swDirs", "swFrom", "swTo", "swStep", "swDwell", "swSettle", "swSmin", "swSmax"].forEach(id => { $(id).disabled = running; });
    if (running && !formTouched) {   /* nach einem Neuladen zeigen, was wirklich laeuft */
      $("swDirs").value = String(sw.dirs);
      const ts = Array.from(new Set(steps.map(s => s.t))).sort((a, b) => a - b);
      if (ts.length) {
        $("swFrom").value = ts[0]; $("swTo").value = ts[ts.length - 1];
        if (ts.length > 1) $("swStep").value = ts[1] - ts[0];
      }
      $("swDwell").value = sw.dwell;
      $("swSettle").value = sw.settle; $("swSmin").value = sw.smin; $("swSmax").value = sw.smax;
    }

    let h = "";
    steps.forEach((s, i) => {
      const key = s.m === MODE_DIS ? "dis" : "chg", has = s.n > 0 && s.in > 0, eta = has ? s.out / s.in : NaN;
      const klass = i === sw.cur && running ? "cur" : (s.st === ST_SKIP ? "skip" : "");
      h += '<tr class="' + klass + '"><td>' + (i + 1) + "</td><td>" + SER[key].name + "</td><td>" + kw(s.t) + "</td>"
        + "<td>" + (has ? n(s.ac) + " W" : "–") + "</td>"
        + "<td>" + (has ? n(key === "dis" ? s.in : s.out) + " W" : "–") + "</td>"
        + "<td>" + (has ? pct(eta) : (s.st === ST_SKIP ? "übersprungen" : "–")) + "</td>"
        + "<td>" + (has && g ? pct(corr(eta, key, g)) : "–") + "</td>"
        + "<td>" + (s.ng ? n(s.grid) + " W" : "–") + "</td>"
        + "<td>" + (s.n || "–") + "</td>"
        + "<td>" + (s.st === ST_DONE || s.n ? s.soc0 + "→" + s.soc1 + " %" : "–")
        + (s.thr ? ' <span class="neg" title="Die Exportbegrenzung hielt die Leistung unter dem Soll">gedrosselt</span>' : "")
        + (s.late ? ' <span title="Messbeginn verzögert, bis der Deye die Leistung bestätigt hat">+' + s.late + " s</span>" : "")
        + "</td></tr>";
    });
    $("swBody").innerHTML = h;
    $("swTblWrap").hidden = !steps.length;

    const c = $("swCheck");
    if (g) {
      const dev = (g.g - 1) * 100;
      c.innerHTML = "Gegenprobe mit dem Eltako-Netzzähler: der Deye meldet seine AC-Leistung "
        + (Math.abs(dev) < 0.1 ? "praktisch genau" : n(Math.abs(dev), 1) + " % zu " + (dev > 0 ? "niedrig" : "hoch"))
        + ' <span class="det">(± ' + n(100 * g.se, 1) + " %, " + g.n + " Stufen, Streuung des Hausverbrauchs "
        + n(g.rms) + " W)</span>"
        + (g.pv ? ' <span class="det">– während des Durchlaufs lief PV, die Gegenprobe ist dann unsicher</span>' : "");
    } else {
      c.textContent = steps.some(s => s.st === ST_DONE)
        ? "Gegenprobe: braucht mindestens drei fertige Stufen über 2 kW Spanne mit frischem Netzzählerwert."
        : "";
    }
  }

  /* ---------- Abfrage ---------- */
  let lastAt = 0, data = null;
  async function load() {
    try {
      const r = await fetch("/api/deye/eff/curve", { cache: "no-store", signal: sig(5000) });
      if (!r.ok) throw new Error("HTTP " + r.status);
      data = await r.json();
      const g = renderCurve(data);
      renderSweep(data.sweep, g);
    } catch (e) {
      $("cvSummary").textContent = "Kurve nicht verfügbar (" + (e.message || "keine Verbindung") + ")";
    }
  }
  window.effCurvePoll = async function () {
    const running = data && data.sweep && data.sweep.state === 1;
    const now = Date.now();
    if (now - lastAt < (running ? 3000 : 15000)) return;
    lastAt = now;
    await load();
  };
  /* Zugeklappt hat das Diagramm keine Breite -- beim Aufklappen neu zeichnen. */
  $("cvCard").addEventListener("toggle", () => {
    if ($("cvCard").open && data) renderSweep(data.sweep, renderCurve(data));
  });
  let rz = null;
  window.addEventListener("resize", () => {
    clearTimeout(rz);
    rz = setTimeout(() => { if (data) renderSweep(data.sweep, renderCurve(data)); }, 200);
  });

  /* ---------- Bedienung ---------- */
  /* von/bis/Schritt -> Liste, wie die Firmware sie nimmt. Das obere Ende
   * kommt immer dazu, auch wenn der Schritt nicht aufgeht. */
  function powers() {
    const a = Math.round(+$("swFrom").value), b = Math.round(+$("swTo").value), st = Math.round(+$("swStep").value);
    if (!(a > 0 && b >= a && st > 0)) return [];
    const out = [];
    for (let w = a; w <= b && out.length <= 20; w += st) out.push(w);
    if (out[out.length - 1] !== b && out.length <= 20) out.push(b);
    return out;
  }
  function sweepParams() {
    return {
      dirs: +$("swDirs").value, p: powers().join(","), n: powers().length,
      dwell: Math.round(+$("swDwell").value),
      settle: Math.round(+$("swSettle").value), smin: Math.round(+$("swSmin").value),
      smax: Math.round(+$("swSmax").value),
    };
  }
  function estimate(q) {
    const dirs = q.dirs === 3 ? 2 : 1;
    return q.n * dirs * q.dwell + (dirs === 2 ? 60 : 0);
  }
  function showEstimate() {
    const q = sweepParams();
    $("swMsg").textContent = q.n > 20 ? "höchstens 20 Stufen – Schritt größer wählen"
      : (q.n && q.dwell > 0 ? q.n + " Stufen je Richtung, Dauer ca. " + dur(estimate(q)) : "");
  }
  ["swDirs", "swFrom", "swTo", "swStep", "swDwell", "swSettle", "swSmin", "swSmax"].forEach(id => {
    $(id).addEventListener("input", () => { formTouched = true; showEstimate(); });
  });
  showEstimate();
  $("btnSwStart").addEventListener("click", async () => {
    const q = sweepParams();
    if (!q.n || q.n > 20) { showEstimate(); return; }
    const what = q.dirs === 3 ? "Entladen und Laden" : (q.dirs === 1 ? "nur Entladen" : "nur Laden");
    if (!confirm("Leistungsdurchlauf starten?\n\n" + what + ", " + q.n + " Stufen von " + $("swFrom").value + " bis " + $("swTo").value
        + " W, je " + q.dwell + " s, insgesamt ca. " + dur(estimate(q)) + ".\n\nDer Akku wird dabei aus dem Netz geladen bzw. ins Netz "
        + "entladen (SoC-Grenzen " + q.smin + " / " + q.smax + " %). Eine Bedienung am Display beendet den Durchlauf.")) return;
    $("swMsg").textContent = "…";
    try {
      const r = await fetch("/api/deye/eff/curve?cmd=sweep&dirs=" + q.dirs + "&p=" + q.p   /* Ziffern und Kommas, roh: der Server dekodiert nicht */
        + "&dwell=" + q.dwell + "&settle=" + q.settle + "&smin=" + q.smin + "&smax=" + q.smax,
        { method: "POST", signal: sig(5000) });
      const d = await r.json();
      $("swMsg").textContent = d.ok ? "gestartet" : ("abgelehnt: " + (d.err || "?"));
      formTouched = !d.ok;
    } catch (e) { $("swMsg").textContent = "Fehler: keine Verbindung"; }
    lastAt = 0;
    await load();
  });
  $("btnSwStop").addEventListener("click", async () => {
    try { await fetch("/api/deye/eff/curve?cmd=stop", { method: "POST", signal: sig(5000) }); }
    catch (e) { alert("Abbrechen fehlgeschlagen – bitte am Display auf Normal stellen."); }
    lastAt = 0;
    setTimeout(load, 1500);
  });
  $("btnCurveReset").addEventListener("click", async () => {
    if (!confirm("Wirkungsgradkurve auf null setzen? Alle Stufen beginnen von vorn.")) return;
    try {
      const r = await fetch("/api/deye/eff/curve?cmd=reset", { method: "POST", signal: sig(5000) });
      const d = await r.json();
      if (!d.ok) alert("Nicht zurückgesetzt: " + (d.err || "?"));
    } catch (e) { alert("Zurücksetzen fehlgeschlagen: keine Verbindung"); }
    lastAt = 0;
    await load();
  });
})();
