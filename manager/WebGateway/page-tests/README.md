# Checks for the web page's Viewer

These files are not part of the program: the build takes only `../page/`. There is no Node on the build machines,
so the Viewer's logic is checked in a browser.

Serve the `WebGateway` folder over HTTP, since a browser does not load the page's scripts from `file://` here:

```bash
cd manager/WebGateway
python3 -m http.server 18766 --bind 127.0.0.1
```

- **`viewer-tests.html`** (`http://127.0.0.1:18766/page-tests/viewer-tests.html`) checks `viewer-core.js`:
  reading lines, the store, conditions, what is shown, rules, profiles and file lines, and fills a store with
  500,000 lines to time it. The first line says how many checks passed; `window.viewerTestResult` holds the counts.
- **`viewer-demo.html`** (`http://127.0.0.1:18766/page-tests/viewer-demo.html#viewer`) is the Viewer with
  `viewer-demo.js` standing in for the gateway: generated lines in logviewer's format, across five services and the
  manager. `?rate=N` sets the lines per second (default 200), `?history=N` the lines made before the start (default
  50,000). `?rate=20000` fills the 500,000-line store in about half a minute.

With the real gateway, run `gui/mock_publisher.py`, which answers the journal server's `services` reads with such
lines, and `tepegoz web --listen 127.0.0.1 --port N` beside it, then open `http://127.0.0.1:N/#viewer`.
