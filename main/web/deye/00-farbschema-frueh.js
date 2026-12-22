
/* Farbschema VOR dem ersten Rendern setzen, sonst blitzt die Seite kurz in der
 * anderen Farbe auf. Nutzerwahl liegt in localStorage ("light"/"dark", nichts =
 * Systemeinstellung); ?theme=light|dark in der URL ueberstimmt einmalig. */
(function () {
  try {
    var q = new URLSearchParams(location.search).get("theme");
    /* Nur ein GUELTIGER Parameter ueberstimmt. Vorher gewann jeder Wert das
     * ODER, also schluckte ein Tippfehler (?theme=drak) die gespeicherte Wahl
     * und die Seite fiel auf die Systemeinstellung zurueck -- waehrend die
     * Leiste unten weiter die gespeicherte Wahl hervorhob. Dieselbe Pruefung
     * wie in urlOverride() weiter unten, damit beide dasselbe meinen. */
    var t = (q === "light" || q === "dark") ? q : localStorage.getItem("theme");
    if (t === "light" || t === "dark") document.documentElement.setAttribute("data-theme", t);
  } catch (e) {}
})();
