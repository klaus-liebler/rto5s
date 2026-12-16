# @rto5s/ui-shell

Anwendungsfenster und Design-System der Weboberflächen von factory_in_a_box, sensact und labathome
(Lit). Bis 2026-11 als `@fiab/ui-shell` in factory_in_a_box (`web_packages/ui-shell`), bis 2026-12-15 als
`@klaus-liebler/ui-shell` in npm-packages; seitdem Teil von rto5s (`web/packages/ui-shell`), die Geräte-Weboberflächen von
rto5s (`web/packages/webmanager-parts`) nutzen es selbst.

- `shell/app-shell.ts` – `<app-shell>`: Titelleiste (Logo, Schnellzugriff, Arbeitsbereich und Host,
  Verbindung, Glocke, Hell/Dunkel, Vollbild, Benutzer/Abmelden), Arbeitsbereich-Umschalter mit Ribbon,
  Arbeitsbereich, Statusleiste. `RegisterApp(path, title, icon, element, { group, description })` je
  Arbeitsbereich, dann `Start(config)`.
- `shell/workspace-app.ts` – `onShow()`/`onHide()` statt connected/disconnected (Elemente bleiben im DOM).
- `shell/status-bar.ts` – `setAppStatus(element, { text, kind, extra })`.
- `shell/ribbon.ts` – `setAppRibbon(element, tabs)`, `openWorkspace(path)`. A tab with `contextual: { color }` is a context tab (like Word's "Table Design"): shown after all others, label and underline in that colour.
- `shell/dialogs.ts`, `shell/icons.ts` (`icon(name, size)`), `shell/router.ts` (History-API, optional Hash).
- `ui/base.css`, `ui/components.css`, `ui/tokens.css` – Grundstil; Dunkelmodus als seitenweite Invertierung
  (`html[data-theme="dark"]`), Ausnahmen invertieren sich zurück.
- `ui/look-hmi.css` – optionales dunkles Leitwarten-Erscheinungsbild (Navy, leuchtende Cyan/Grün/Bernstein/Rot-
  Akzente, Glas-Karten, Pillen): `Start({ ..., look: "hmi" })` setzt `html[data-look="hmi"]` und blendet den
  Hell/Dunkel-Umschalter aus. Alles ist auf dieses Attribut beschränkt, ohne die Option bleibt der klassische Look.
  Die App importiert die Datei selbst (die Shell tut es nicht), damit Apps im klassischen Look sie nicht mitschleppen.
  Die Inhalte der Arbeitsbereiche ziehen in `@klaus-liebler/web-components/style/look-hmi.css` nach.

Keine Paket-Übersetzung: die Quellen werden direkt importiert (`"exports": {"./*": "./src/*"}`). Für
Verbraucher per `file:`-Link:

- `lit` als eigene Abhängigkeit und in `vite.config` `resolve.dedupe: ["lit", "lit-html", "@lit/reactive-element"]`,
  sonst landet lit zweimal im Bundle;
- `experimentalDecorators: true` in der tsconfig des Verbrauchers (Typprüfung der Decorators); übersetzt werden die
  Quellen mit der tsconfig dieses Pakets (`useDefineForClassFields: false`).

```
npm install
npm test          # vitest (happy-dom)
npm run typecheck
```
