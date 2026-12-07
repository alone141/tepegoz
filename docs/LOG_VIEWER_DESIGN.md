# Log viewer in the web page

**Status: released in 0.4.0** (2026-12-07), every step below; built on the branch `feature/log-viewer`. A view of the web page for
reading and filtering the services' logs: the capabilities of logviewer 0.1.0, as listed in Turkish by the user on
2026-12-07, adapted to how Tepegöz reads logs. What was checked, and what was not, is at the end.

## Decisions (the user's, 2026-12-07)

| Question | Decision |
|---|---|
| Where | The web page only. Göz keeps its Journal tab as it is. |
| Which logs | Several services, and the manager, merged into one list by time. |
| Profiles | Kept in the browser; any profile can be saved to a file and loaded from one. |
| Placement | A new view, **Viewer**, beside Logs. Logs keeps the unit status, the cgroup processes and a process's log. |

## How it differs from logviewer's list

- **Time:** logviewer stamps each line when it arrives. Here lines arrive in batches, so the viewer uses the
  journal's own time of each line (microseconds), which the ±T ms context of the event view needs.
- **Level:** taken from the line's text (`[INFO ]`). Everything a service prints to stdout reaches the journal as
  priority 6 (info), so the journal's priority only fills in for lines without a level of their own.
- **Item 10, the log file:** the journal already keeps every line with its time, and the page's Recording view
  writes files. What the viewer adds is opening such a file, or any text file, with the same filters.
- **Not taken over:** starting an exe under ConPTY, Ctrl+C, Job Objects: the manager runs the services.

## The manager's side

The journal server (port 6670) gets a request kind `services`, and the gateway an API to match:

- **Request:** `journal`, `services`, `NAME,NAME,...`, lines, after-cursor. Each name is a service's
  `ProcessName` or `pm`, the manager's own cgroup `task_pm`, at most 256 names. One `journalctl` call matches
  `_SYSTEMD_CGROUP=<parent>/task_<name>` for each (journalctl ORs matches of one field), so the lines come merged
  and in time order, with one cursor. Up to 10,000 lines a read (the other kinds keep their 1,000), and
  `--output-fields=MESSAGE,PRIORITY,_PID,_SYSTEMD_CGROUP` to keep the answer small.
- **Gateway:** `GET api/journal?kind=services&value=a,b,pm&lines=N&cursor=C` answers
  `{"entries":[{"service":"a","pid":12,"timeUs":...,"priority":6,"message":"..."}],"cursor":"...","full":false}`.
  `service` is the name from the entry's cgroup (`pm` for the manager); `full` says the answer reached the line
  limit, so the page asks again at once instead of waiting.
- **As built:** a `services` read may print up to 16 MiB (the other kinds 4 MiB), since 10,000 real entries come
  to about 4.8 MB with the fields journalctl always adds; a read cut shorter only answers `full: false`, and no
  line is lost. The protocol version is 3. The gateway checks only that the names are separated by single commas;
  the journal server checks each name and refuses more than 256.
- **journalctl and the cursor:** journalctl's source (v245, Ubuntu 20.04's, and v255) handles a cursor before
  `-n`: it seeks to the cursor, skips to the entry after it and prints forward, so `-n N --after-cursor=C` gives the
  oldest N entries after C. The skip assumes C's own entry is among those matched, so a reader must not read on
  from a cursor with fewer services than before. The page therefore only ever adds services to a running read;
  choosing fewer in **Services...** reads afresh.

## The page's side

Plain JavaScript for Firefox 75, like the rest of the page: no regex lookbehind or named groups, no `replaceAll`.

- `viewer-core.js`: parsing, the line store and the filter logic, without the DOM, so a browser test page
  (`manager/WebGateway/page-tests/`) can check it. There is no Node on the build machines.
- `viewer.js`, `viewer.css`: the view: the service choice, the list, the panels, rules, search, the menu,
  profiles, opening a file.
- `viewer-events.js`: the event view.

**Line store.** Each line is parsed once, when it arrives: level, source, tag path and key=value pairs are kept as
small numbers into tables of the names seen, beside the line's text. At most 500,000 lines (a setting); the
oldest leave first. The list draws only the rows in sight, and a change of filters is worked through in slices,
with progress shown, so the page does not freeze.

**What is shown:**
`(exempt level OR (passes the panels AND matches a Show rule, when there is one, AND matches the search))
AND matches no Hide rule`. Exempt levels are WARN and above, on by default.

## Steps

1. The manager's side: the `services` request, the gateway's API, tests, and the Göz test publisher answering it
   with lines in logviewer's format, to develop against.
2. The viewer: parsing, the line store, the live list with follow, the detail pane, level colours.
3. Level, source and tag panels with counts; rules; search; the WARN exemption.
4. The right-click menu, including "follow this corr".
5. The event view.
6. Profiles, and opening a file.
7. A check with 500,000 lines, a run on a real system, and the usage guide.

## Checked (2026-12-07, in WSL1 and the app's Chromium browser)

- **The core:** 96 checks in `page-tests/viewer-tests.html`. Filling a store with 500,000 lines took 1.9 s;
  filtering them 0.28 s.
- **The view, against a stand-in** (`page-tests/viewer-demo.html`): following and "Back to the end", the panels,
  rules, both search modes, the WARN exemption, the right-click menu and "follow this corr", the event view in both
  spans and in All mode, profiles saved and loaded again. At 20,000 lines a second with 500,000 kept, no task held
  the page longer than 36 ms, and a filter change over all 500,000 lines took about 0.4 s, in slices. The JavaScript
  heap held about 360 MB, the stand-in's own lines included.
  - Two faults found that way and fixed: once the store was full, a batch of new lines overflowed the list of shown
    lines, which then counted more lines than the store held; and moving that list to the front of its buffer at
    every new line held the page for 6 s.
- **The manager's side:** 11 new journal server tests (53 in all), 4 journal client tests (37), new gateway tests
  (143 in the gateway's program); parsing a 10,000-entry answer takes 0.07 to 0.09 s, and a whole
  `GET api/journal?kind=services&lines=10000` about 0.17 s. Göz's 44 tests, the whole suite (846) and the 12
  scenarios pass.
- **End to end:** the page from this branch, served by the real `tepegoz web`, reading `gui/mock_publisher.py`,
  which answers `services` reads with lines in logviewer's format: lines of seven services and the manager merged,
  commands and answers of different services tied by `corr`.

## Checked on a real journal (2026-12-07, the trial VM: Ubuntu 24.04, systemd 255, no hardware acceleration)

- **The read:** the `.deb` from this branch installed, and later upgraded over itself. Three services logging in
  logviewer's format (`vradar` about 50 lines a second, `vfusion` answering its KeepAliveCommands with the same
  `corr`, and `vburst`, 15,000 numbered lines at once). `--output-fields` works; each line came with its service,
  pid, time, priority and message.
- **Reading on from a cursor:** 15,000 burst lines read from a cursor taken before it, 1,000 at a time, came in
  order with none missing, every answer `full` until the last. So `-n N --after-cursor=C` gives the oldest N
  after C, as journalctl's source said.
- **Found there: journalctl can be slower than the server allows.** This VM needs 9.2 s for 10,000 entries, and
  the journal server gives journalctl 5 s, so every 10,000-line read was refused and the page would never have
  caught up. A real machine is many times faster, but a slow one or a large journal can meet the same limit. The
  page now halves its step after a read refused for taking too long, grows it back by a quarter after ten quick
  reads in a row, and does not grow past 80 % of a refused size for 5 minutes. The status line says when it reads
  in smaller steps. In the VM, through the forwarded page, the Viewer settled at 2,000 lines a read and got all
  15,000 burst lines in order.
- **The manager's own lines** read `[I] Broker: ...` and `[I] [vburst] pid 42 terminated by signal 15`: one-letter
  levels are read as INFO, WARN and so on, a source loses its colon, and a bracketed word is a tag, not a source.
- **journald's rate limit:** 10,000 lines in 30 s per unit by default, and every service runs inside
  `tepegoz.service`, so they share it. journald scales it up with the disk's free space; in the VM 15,000 lines in
  6.7 s were not cut. On a target with a fuller disk lines could be dropped, before the Viewer sees them. Setting
  `LogRateLimitIntervalSec=` and `LogRateLimitBurst=` in the unit would decide it; that is left to decide.

**Not checked:**

- **Ubuntu 20.04's journalctl (systemd 245)** itself: `--output-fields` exists since systemd 236, but it has only
  run with 255.
- **Firefox 75.** The code avoids what came after it, but it has run only in a current Chromium.
- **A long run,** for memory over hours.
- **One flaky test elsewhere:** `StatusClientTest.AppliedReloadIsToldWithTheNames` failed once in a full parallel run
  (its stand-in's reports came after the short wait) and then passed 20 times alone and 12 times in four parallel
  copies. Neither it nor the code it tests changed here.
