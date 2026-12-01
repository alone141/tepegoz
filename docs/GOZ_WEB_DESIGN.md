# Göz in the browser: design note

Written on 2026-11-27. **Status: built** on the branch `feature/goz-web` (2026-11-30): the page does what Göz
does, and the manager serves it itself. Every decision was settled by 2026-12-01; see
[Decisions that are yours](#decisions-that-are-yours). The summary and the sections up to
[Step 1](#step-1) are the proposal as it was written, with notes where a decision changed it.

## Summary

- **Recommendation:** yes, as the way to retire the Python Göz, but after the next release and in a particular
  shape. The page is served by `tepegoz web`: the same binary, run as a second, unprivileged process.
- **Not inside the manager:** the manager runs as root and keeps the services alive. A web server that reads
  requests from the network does not belong in that process.
- **A login from the first version:** a page in a browser can be reached by any other page open in that browser.
  Through the service registry that would mean running a program as root. *Decided otherwise: the page asks for a
  name, which is recorded and not checked (decision 3); the gateway's checks of `Host` and `Origin` stay.*
- **What it buys:** a viewing machine needs a browser and nothing else. The Python 3.8 pins, the carried package
  folder, the newer pip and `libxcb-cursor0` all go, on Linux and on Windows.
- **What it does not buy:** one language. Python leaves the product, and JavaScript enters it.
- **Cost:** a full rewrite of Göz's 7,833 lines, plus a server part of roughly 2,000 to 3,000 lines of C++. My
  estimate is 12 to 14 working days and your review of how each view looks, or 14 to 17 days with the later step
  that closes the manager's own ports. The trial did not change it, but left one point open that could: see
  [What the trial showed](#what-the-trial-showed).
- **No hurry:** Göz runs on the Ubuntu 20.04 targets today with the pinned packages, so nothing forces this.

The earlier study of a C++ Göz (`docs/GOZ_CPP_FEASIBILITY.md`, on the local branch `feature/goz-cpp`) did not
look at a browser. This note stands beside it as one more choice.

## What was checked

| Fact | How |
|---|---|
| What Göz does, feature by feature | `docs/USAGE.md`, "Monitor GUI", and the sizes of `gui/*.py` |
| The five protocols | `docs/ARCHITECTURE.md`, "Messaging" |
| What the C++ side can already do | The headers of `StatusClient`, `RegistryClient`, `CommandWatch`, `StatusTable` and `ServiceRegistry` |
| Where the manager listens | `TepegozCommands.hpp` and `main.cpp`: 5557, 6667, 6669 and 6670 on every interface, 6671 on 127.0.0.1 unless `RemoteRegistration: true` |
| Password hashing without a new library | `crypt_r` with a `$6$` (SHA-512) salt, compiled with GCC 10 and run in the WSL Ubuntu 20.04. It is in `libcrypt1`, a package of priority "required" |
| The oldest browser a target can have | `apt-cache madison firefox` in the same Ubuntu: 20.04 was released with Firefox 75 |
| What systemd on 20.04 offers | Version 245 |
| The system's TLS library | `openssl version` there: 1.1.1f, with no headers installed |
| That a service cannot run under another account | The keys `Process` reads: none names a user |
| Who can read `tepegoz.yaml` | `InstallConfig.cmake.in` installs it as an ordinary file, readable by everyone |
| The HTTP libraries | Each project's own pages, read on 2026-11-27. See [The HTTP library](#the-http-library) |
| Whether a browser can speak ZeroMQ to the manager | libzmq's `NEWS` and `zmq.h`: its WebSocket transport is a draft API, off in stable builds |

Whether the library compiles as C++20 and how large the binary becomes were open when this was written. The
trial answered both; see the next section. How the page behaves in Firefox 75 is still not checked.

## What the trial showed

Done on 2026-11-30 on the branch `feature/goz-web`, built with GCC 10.5 as C++20 in the WSL Ubuntu 20.04.

**What was built:**

- **The library:** `httplib.h` and `LICENSE` of cpp-httplib 0.67.0 in `manager/third_party/cpp-httplib/`, with
  their hashes in `third_party/README.md`.
- **The module `manager/WebGateway/`:** it follows the reports on 6667 with `ParseReport` and `StatusTable`,
  and serves the page, `GET /api/services` and the stream `GET /api/events`. 670 lines of C++ and 610 of tests.
- **The command `tepegoz web`,** with `--port N`. It listens on 127.0.0.1 only, because the trial has no login.
- **The page:** `index.html`, `goz.css` and `goz.js`, 350 lines together, showing the table of `tepegoz status`.

**The questions it was for:**

| Question | Answer |
|---|---|
| Does the header build as C++20 with GCC 10? | Yes, with no warning under `-Wall -Wextra -Wpedantic`, also when it is included as an ordinary header |
| What does it cost the build? | Each file that includes it takes 11 to 13 s and 0.5 to 0.6 GB of memory to compile. Two files do: the module and its test. The module's header names no HTTP type, so nothing else pays. |
| How much does the binary grow? | `tepegoz` goes from 2,358,216 to 2,823,456 bytes; stripped, from 1,945,056 to 2,297,376, which is 352 KB or 18 % more |
| Does it need anything at run time? | No. The same system libraries as before. |
| How do the page's files get into the binary? | A CMake script run at build time (`EmbedPage.cmake`) writes them into a C++ source as arrays of bytes, again whenever a file changes. No tool besides CMake. The 9.6 KB of page are a 51 KB source. |
| Does a stream work? | Yes. The page gets each report as the manager sends it, every 500 ms. Stopping the gateway ends an open stream in 0.2 s, and 16 streams whose readers have left free their places within about 2 s. |

**Found on the way.** None of these was known when the note was written:

- **The library turns SIGPIPE off for the whole process** when a server object is made, and a program started
  from that process inherits it. Inside the manager every service would start with SIGPIPE ignored. This is one
  more reason for choice B, a process of its own.
- **Its default socket options set `SO_REUSEPORT`,** with which two gateways can listen on one port and share
  the connections. The gateway sets `SO_REUSEADDR` instead. WSL1 treats that option as Windows does and still
  lets a second listener in, so the test of it is skipped there and has not run anywhere yet.
- **The thread pool grows on demand** in this version, from a base to a maximum. The gateway sets 4 to 24
  threads and refuses a 17th open stream, so ordinary requests are answered while every stream is open. A test
  holds 16 streams open and checks both.
- **A check of the `Host` header is in from the start.** A request under any name but this machine's own gets
  403, so another site cannot read the page's data by pointing its own name at 127.0.0.1.
- **The library has grown** a WebSocket server and a client for server-sent events since the facts were read.
  Neither is used.

**A request that gets no answer, in WSL1.** Now and then a request to the gateway gets no answer there. The
server finds nothing to read on the new connection for the 5 s it waits and closes it.

- **How often:** with the library alone, 2 of 4,000 requests. In the gateway's tests, 2 of 80 runs of its suite
  had one in the trial, and more after step 1, whose tests make more requests. The suite is not steady in WSL1.
- **Where it lies (found after step 1):** in WSL1's sockets, not in the library or the gateway. Plain sockets in
  Python, with no HTTP library, lose the request the same way: 2 of 3,000, and 6 of 3,000 when another connection
  had just closed. Their `poll` never reports the data that was sent.
- **Not yet done:** a run on a real Linux kernel, to see it fall to 0 there. The two programs and the steps are in
  [goz-web-trial/README.md](goz-web-trial/README.md).

**Checked:**

- **28 tests** in `WebGatewayTest.cpp`, with a stand-in manager and real sockets. In WSL1 27 of them run and one
  is skipped.
- **The rest of the tree:** the other 597 tests pass, and so do the 12 scenarios, with `web` linked into the
  program.
- **A run of the real manager** with the `everything` test configuration beside `tepegoz web`, looked at in a
  current browser on this machine. The table follows the services, shows "No report for 12s" once the manager
  is stopped, and says that its server does not answer once the gateway is stopped too.

**Not checked:**

- **Firefox 75.** The page was opened in a current browser only. It is written to that version's limits from
  what I know of them, not from a run.
- **A real Linux kernel.** Everything ran in WSL1. The WSL1 fault above should vanish there, and the test that
  a second gateway on one port is refused only runs there.
- **Under systemd,** as a unit with its own account.
- **A long run.** Nothing ran for more than minutes, so a slow leak of memory or threads would not have shown.

### Left for step 1

These were left by the trial; step 1 settled the first two. See [Step 1](#step-1).

- **The rules of the status table were written twice.** `StatusTable` now gives the cells of a row
  (`StatusTable::Cells`), which `tepegoz status` and the page both use.
- **The listen address was fixed** to 127.0.0.1. `--listen` and `--host` now set it and the names accepted.
- **The gateway prints to its standard output** and does not use `Logger`. Under systemd that output goes to the
  journal, which is where its record of actions is read.
- **The name on the page** is the plain word Tepegöz, with no mark. Both are still yours to choose.

## Step 1

Done on 2026-11-30, on `feature/goz-web`, after your decisions of that day (see
[Decisions that are yours](#decisions-that-are-yours)).

**The gateway is split by area,** so the areas still to come can be written side by side:

| File | What it does |
|---|---|
| `HttpServer.cpp` | The only file that includes `httplib.h`. Handlers see the server's own small request and response types, so the library can be replaced in this one file. It also holds the `Host` and `Origin` checks, the name check and the limits. |
| `ReportFeed.cpp` | Follows the reports on 6667 and keeps the newest as the page's JSON |
| `EventStream.cpp` | The one stream per page. Each area adds a part to it; the stream wakes on any change and sends each part's news. |
| `ActionLog.cpp` | Who did what: printed to the gateway's output, and the last 200 kept for the page |
| `CommandSender.cpp` | Start, stop and restart, sent as Göz sends them: a new connection for each, waiting up to 10 s for accepted or refused. The identity was `GUI` in step 1; it is `WEB` since [The page's own identity](#the-pages-own-identity). |
| `StatusArea.cpp`, `CommandArea.cpp`, `ActivityArea.cpp` | The requests of each area, declared in `Areas.hpp` |

**A name instead of a login,** as you decided:

- **On the page:** it asks for a name before anything else and keeps it in the browser.
- **With every change:** a request that changes something must carry the name in the header `X-Tepegoz-User`.
  The gateway refuses it without one.
- **The record:** each action is written with the name and the address it came from, such as
  `Action by Ayşe from 10.0.0.7: restart flaky: accepted by the manager`. It goes to the gateway's output, and
  the page's **Activity** view shows the last 200.
- **What it is not:** the name is not checked, so anyone who reaches the page can act under any name. Viewing
  needs no name at the server.
- **Other sites:** a web page on another site cannot make a browser send that header without the gateway's
  consent, which it never gives. The header therefore also does the work a session cookie would have done
  against them. An `Origin` that is not the page the browser asked for, port included, is refused too.

**Reaching it from other machines:**

- **The default stays 127.0.0.1.** `tepegoz web --listen 0.0.0.0` serves every address of the machine, and then
  says at start that anyone who reaches the port can act.
- **Accepted names:** the gateway takes the machine's name and its addresses in `Host`. `--host NAME` adds a name
  such as one the machine has in DNS.

**The page** is a frame (`app.js`) with the name, the views, and the one stream, and one file per view:
`services.js` (the table, with **Start**, **Stop** and **Restart** on each row) and `activity.js`. Every file in
the page folder is compiled in, so a view is added by adding its file.

**Checked** in WSL1:

- **The gateway's 44 tests,** 9 of them with a stand-in broker for the commands, and 4 new ones for
  `StatusTable::Cells`. Repeated many times they fail now and then in WSL1, each time a request with no answer
  for 5 s: the WSL1 fault above. A test that aborted the program after such a failure was fixed.
- **The rest of the tree:** all its tests and the 12 scenarios pass with step 1 in it.
- **A real run:** the real manager with the test services and `tepegoz web` beside it, in a current browser. The
  page asked for a name; **Stop** and **Start** on `steady` were accepted by the manager, and both showed in
  **Activity** and in the gateway's output.

**Not checked:** Firefox 75, a real Linux kernel, and a second browser tab or machine acting at the same time.

**Then still the case:** the gateway took the identity `GUI` for each command, so a Göz running at the same time
lost its connection's identity until its next command. The gateway has had an identity of its own, `WEB`, since
2026-11-30: see [The page's own identity](#the-pages-own-identity).

## Steps 2 to 5

Done on 2026-11-30, on `feature/goz-web`: five areas built side by side by five agents, each in a worktree of its
own, then merged here. Each area is a `*Area.cpp`, a view file and a stylesheet in the page folder, and a test
file.

| View | What it shows and does | Server |
|---|---|---|
| **Service** (`#service/NAME`, from a name in **Services**) | Tiles, a state band and graphs of CPU, memory, and GPU and VRAM when there are figures, over the last 1, 5 or 15 minutes | `ServiceHistory` keeps each service's last 15 minutes, up to 1,800 reports; `GET /api/history?name=` |
| **Logs** | The manager's unit status and journal; a service's journal, its cgroup processes, and one process's own log | `GET /api/journal`, `/api/unit-status`, `/api/members`, through `JournalClient`. The page asks every 2 s with its cursor; the gateway keeps nothing per reader. |
| **Network** | The broker's tiles, its connections with their rates and "quiet" state, and the last 500 events | `NetworkFeed` follows `BrokerStatus`, which now wakes the streams on each status; `GET /api/network` and the stream events `network` and `brokerEvents` |
| **Registry** | Göz's service dialog: add, edit, duplicate, remove, and **Check**, a dry run | `GET`, `POST`, `PUT`, `PATCH`, `DELETE` on `/api/registry`. A change from another machine is refused unless the manager has `RemoteRegistration: true`. |
| **Recording** | Choose journals, start and stop, the list of recordings, downloads | `LogRecorder` writes into `--records DIR` on the manager's machine, one folder per recording, Göz's file names, stopping by itself at 1 GiB. Without `--records` recording is off. No deleting. |

- **Recorded with the name:** every change of the registry (also a refused one, not a dry run), and each start
  and stop of a recording, besides the commands.
- **The one change to the manager:** the registry's `version` answer has `remoteRegistration`, so the gateway
  follows the setting the running manager uses. An older manager leaves it out, and the gateway then allows no
  change from another machine.
- **Edit sends only the changed keys** (`PATCH`), so a service left as it was is not marked "restart to apply".
- **The HTTP adapter** can now add headers and send a file in pieces, for downloads.

**Checked** in WSL1:

- **Tests:** 126 tests of the gateway and 35 of `BrokerStatus`. All 796 tests of the tree pass but for requests
  lost to the WSL1 fault above (2 in the last full run), and so do the 12 scenarios. No warning, also under
  `-Wall -Wextra -Wpedantic`.
- **A real run in a current browser:** the real manager with the test services, and `tepegoz web --records`. Every
  view showed live data:
  - a service's graphs filled;
  - the network page showed the heartbeat connections and their joins and leaves;
  - **Check** in the registry dialog got the manager's answer and the file it would write;
  - a recording of two journals started, stopped and downloaded with its file name, while two attempts at other
    paths got 404;
  - **Activity** listed both recording actions with the name.

**Not checked:** Firefox 75; a real kernel, systemd, journald and cgroups (in WSL1 the journal server finds no
unit and no journal, so logs and recordings stayed empty); registering, changing or removing a service for real
through the page (only the dry run); a change from another machine.

**Left:**

- **Step 6:** an identity of the gateway's own, and the manager's ports closed to the network. *The identity was
  done on 2026-11-30; the ports stay open, decided on 2026-12-01 (decision 10).*

## Run by the manager

Done on 2026-11-30, at your word: "once the tepegoz binary is run, all of this should be accessible anywhere".
Of three ways (a child process, inside the manager, a systemd unit beside it), you chose the child process, as
`nobody`.

- **The manager starts the page by itself** (`manager/WebChild`), once its broker is bound: its own binary again,
  from `/proc/self/exe`, as `tepegoz web --listen 0.0.0.0 --port 6672 --records /var/lib/tepegoz/records`.
- **As `nobody`** when the manager is root. The manager first makes the records folder and gives it to `nobody`.
  When the manager is not root, as in tests, the page runs as the same user, and a records folder it cannot make
  turns recording off with a warning.
- **Started again when it fails,** after 1 s, doubling to 30 s while it keeps failing, as when another program
  holds the port. A page ended with exit code 0 was stopped from outside, by SIGINT or SIGTERM, and is left
  stopped until the manager starts again.
- **Stopped with the manager,** after the services, so it shows them stopping. It has a process group of its own,
  so a Ctrl+C in the terminal reaches only the manager, and `PR_SET_PDEATHSIG`, so it ends if the manager is
  killed.
- **Settings:** `Tepegoz: Web` with `Enabled`, `Listen`, `Port`, `Hosts` and `Records`, read at start-up.
- **No systemd unit of its own** is needed any more, and the account question of decision 2 is settled.

**Checked** in WSL1: 16 tests of `WebChild` and two of the manager's; the real manager with the test services
brought up the page on every address, answering on the machine's name and address, as a child in a group of its
own. After a SIGKILL it was back within 1 s. When the manager stopped, no page was left. **Not checked:** the
manager as root, so the change to `nobody` and the folder given to it (WSL1 here runs without root); systemd.

## The filter and the Usage view

Done on 2026-11-30, at your word ("Yes, add them"): the two parts of Göz the page still lacked.

- **The filter:** a box above the Services table, as Göz's "Filter processes". It shows the rows whose name has the
  text, in any case, and says how many of all are shown, or that none matches.
- **The Usage view:** Göz's Resource usage window, which its **Pop out** opens. It has every service's CPU, memory,
  and, when there are figures, GPU and VRAM:
  - large graphs, two a row, with a line of its own colour for each service, from Göz's palette;
  - a list of the services, whose names in their colours are the legend; a ticked service is on the graphs, and
    one unticked by hand stays so when it comes back;
  - All, None, and a double-click on a name to show that one alone;
  - 1, 5 or 15 minutes, starting on 5 as Göz's window does;
  - where the pointer is, each service's value, largest first.

  The Service view's **Pop out** opens it in a browser tab of its own, as Göz opens a window. It is also a tab of
  the page.
- **The server:** `GET /api/usage` gives every service's last 15 minutes at once, as `/api/history?name=` gives one
  (`ServiceHistory::AllJson`); the view then adds each report.
- **The graphs** are drawn by one file, `charts.js`, for both views. The Service view draws as before.

**Checked** in WSL1: 6 more tests of the gateway (133 in all); in a current browser with the real manager and the
test services, the filter, the list, All, None, the double-click, the value list under the pointer, both layouts,
and the Service view after the move to `charts.js`. **Not checked:** Firefox 75; GPU figures, since no service here
has any.

## The page's own identity

Done on 2026-11-30, at your word ("Yes, do it"): the first part of step 6.

- **`WEB`:** the gateway sends Start, Stop and Restart under the identity `WEB` instead of Göz's `GUI`. The manager
  takes commands from `WEB` as from `GUI`, and answers each on its own identity, so a Göz and the page never take
  each other's connection, and with it an answer, over. Version information now goes to whoever asked.
- **One command at a time** in the gateway: its browsers share `WEB`, so two commands sent at once would take it
  over from each other the same way. Each waits for the one before, which the manager answers within milliseconds.
- **`WEB` is a reserved name,** as `GUI` is: a service's heartbeats come under its `ProcessName`, so a service
  called `WEB` would be taken for the page. A configuration with such a service has it ignored, with a problem,
  and the registry refuses the name. Göz, its stand-in manager and the page's dialog know the new name too.

**Checked** in WSL1:
- every test of the tree, the 12 scenarios and Göz's 44 tests, among them a new test of four browsers sending
  at once;
- against the real manager, 30 commands sent as Göz sends them and 30 through the page at the same moments:
  every one was answered. With both under `GUI`, as before, one answer of 60 was lost in the same run.

**Nothing is left of step 6:** the manager's ports stay open to the network, decided on 2026-12-01 (decision 10).

**The machine's full name** (2026-11-30): you found the page opened only as `127.0.0.1`. From this machine it
opened under every name but its full DNS name, `BLG2A-BB08184.tbtk.gov.tr`, which got an empty 403. On every
address the gateway now also accepts the names DNS gives the machine's own addresses (reverse lookups, waited for
at most 3 s at start). Only the network's DNS decides those, so the protection against DNS rebinding holds. A
refused request now says why, lists the accepted names, and says how to add one (`Web: Hosts`).

**Through a port forward** (2026-12-01): on a real Ubuntu 24.04, reached from Windows through a forward from port
16672 to 6672, the page refused itself (`Host: 127.0.0.1:16672`, 403). The `Host` check wanted the gateway's own
port, which a port forward, an SSH tunnel or NAT changes. It now compares only the name, which is all that
matters against DNS rebinding: an attacker chooses the port of their own address anyway. A request that changes
something must have no `Origin`, or `http://` followed by its `Host`, port included, so a page that another
program serves on this machine still cannot send commands.

## What Göz does today, and where each part would go

"The gateway" is the `tepegoz web` process.

| What Göz shows or does | Comes from | In the browser |
|---|---|---|
| The service list, a service's tiles, its state band and graphs | Health reports on 6667, every 500 ms | The gateway decodes them with `ParseReport` and pushes them as JSON. It also keeps the last 15 minutes, which is what Göz keeps, so a page that opens shows history at once. Göz starts empty. |
| **Start**, **Stop**, **Restart** | A 65-byte command through the broker on 5557, answered with accepted or refused | A request to the gateway, which sends the command with `SendCommand` |
| The network manager's page | The broker's status on 6669, already JSON | Passed on as it is |
| The manager's page, a service's **Journal** tab, a process's own log | The journal server on 6670 | A request to the gateway every 2 s, with the journal cursor, as Göz does |
| **cgroup PIDs** | The journal server's `members` request | The same, as JSON |
| **Add service…**, **Edit…**, **Duplicate…**, **Remove…**, **Check** | The service registry on 6671, JSON both ways | The gateway passes the request and the answer on. The form is rebuilt in the page. |
| **Record logs** into a folder | Journal reads, written by Göz on its own machine | Changes shape: a browser cannot write into a folder. See the decisions. |
| **Connection** and **HOST** | The five endpoints | Gone. The address bar names the machine, and a page shows one manager. |
| **Pop out** graphs | A second window | The Usage view, in a tab of its own (see [The filter and the Usage view](#the-filter-and-the-usage-view)) |
| Its own title bar and window frame | Qt | Gone |
| **Browse…** in the service dialog | A file dialog, only with a local manager | Gone. Paths are typed, as they already are for a remote manager. |
| Reading logs itself for an older manager | `journalctl` on Göz's machine | Gone. The gateway and its manager are one binary, so one version. |

## Where the web server runs

| | A. Inside the manager | B. `tepegoz web`, a second process | C. The browser speaks ZeroMQ |
|---|---|---|---|
| What it is | HTTP threads in the supervising process | The same binary started with `web`, under its own account, connected to the manager's ports on 127.0.0.1 | A static page that connects to the manager's sockets directly |
| Runs as | root | An account with no rights of its own | Not applicable |
| A fault in the web code | Can stop the manager, and with it every service | Stops the page. systemd restarts it. | Not applicable |
| What an intruder gets from a flaw in it | root | An account that can do what a logged-in viewer can | Not applicable |
| Extra ports | One | One | None |
| Verdict | No | **Recommended** | Not possible: libzmq's WebSocket transport is a draft API, disabled in stable builds, and the health reports are raw structs |

The manager could also start the gateway as one of its own services. It would then run as root, because a
service definition has no key for another account. A systemd unit with `User=` is the simpler way.

## The gateway

**Process.** `tepegoz web` becomes one more command of the binary, beside `status` and `reload`. A second unit,
`tepegoz-web.service`, starts it after `tepegoz.service` under an unprivileged account. How that account is made
at install time is a packaging detail to settle: `cmake --install` already runs steps as root, and systemd 245
can also make one up per start (`DynamicUser=`).

**Connections to the manager,** all on 127.0.0.1:

| Port | Socket | For |
|---|---|---|
| 6667 | SUB | Health reports |
| 6669 | SUB | The broker's status and events |
| 5557 | DEALER, identity `WEB` (first `GUI`) | Commands, on a new connection for each, as Göz does |
| 6670 | DEALER | Journal reads, the unit's status, cgroup members |
| 6671 | DEALER | The service registry |

**The HTTP interface,** as a first proposal:

| Request | Does |
|---|---|
| `GET /` and the page's files | The page. The files are compiled into the binary, so there is nothing to install beside it. |
| `POST /api/login`, `POST /api/logout` | Starts and ends a session |
| `GET /api/events` | One stream of server-sent events for the page: reports, broker status, broker events |
| `GET /api/services` | The latest reports and the kept history |
| `POST /api/services/NAME/start`, `/stop`, `/restart` | A command. The answer is accepted, refused, or no answer within 10 s. |
| `GET /api/journal`, `/api/unit-status`, `/api/members` | The journal server's requests |
| `GET`, `POST`, `PUT`, `PATCH`, `DELETE` on `/api/registry` | `list` and `show`, `add`, `replace`, `update`, `remove`; `dryRun` for **Check** |

- **Live updates are server-sent events, not WebSocket.** Data only flows to the page; commands are ordinary
  requests. A browser reconnects such a stream by itself, and the server needs no second protocol.
- **One stream per tab.** Over HTTP/1.1 a browser allows six connections to one machine, across all its tabs, so
  the page multiplexes everything into one stream and fetches logs with ordinary requests. More than six tabs on
  one manager would wait for each other.
- **No JSON library is needed.** `ServiceRegistry` writes JSON (`JsonObject`, `EmitJson`), and `ConfigSection`
  reads it, since JSON is YAML.
- **New C++ besides the HTTP part:** a client for the journal server, of which only the server exists, and a
  reader for the broker's status.
- **Threads:** one thread owns the ZeroMQ sockets and keeps the latest state; the HTTP threads read that state
  and hand it requests.

**What the manager itself must change:** nothing for a first version. Two changes belong to a later step:

- **An identity of its own for the gateway.** The manager answers commands only to the identity `GUI`, and two
  clients with that identity take each other's connection over. While Göz and the gateway both run, that known
  limit applies between them. *Done on 2026-11-30: the gateway is `WEB`.*
- **A setting to listen on 127.0.0.1 only.** Once the page is how people look in from other machines, the four
  open ports can close. That is also the moment Göz stops working from another machine. *Not to be built: the
  ports stay open, decided on 2026-12-01 (decision 10).*

## Security

**Compared with today.** The manager's ports take commands from anyone on the network, so a login on the page
adds protection only for the page. The real gain comes with the two later steps together: the manager's ports
closed to the network, and the page the only way in.

**What a browser adds.** A program has to be on the network to reach today's ports. A page in a browser can be
made to send requests by any other page the same person has open. So the gateway needs all of these from the
start:

- **Login:** a password, checked against a `crypt(3)` hash in a file that only the gateway's account can read.
  `openssl passwd -6` makes such a hash. The file is separate from `tepegoz.yaml`, which others may read.
  *You decided on 2026-11-30 against a password: the page asks for a name, which is recorded and not checked.
  See [Step 1](#step-1).*
- **Session:** a random token from `getrandom`, in a cookie marked `HttpOnly` and `SameSite=Strict`, with an
  expiry. *Not needed without a password: the name travels in a header with each request.*
- **Where a request comes from:** every request that changes something is refused unless its `Origin` and `Host`
  name the gateway itself. The accepted names are a setting.
- **Limits:** on login attempts, request size, open streams and idle time.

**Registering through the page.** You decided that registration is local unless `RemoteRegistration: true`. The
gateway is a local client, so without a rule a browser on another machine could register through it. The rule I
propose: the gateway refuses registry changes that come from another machine unless `RemoteRegistration` is
true. Viewing what is registered stays allowed.

**Transport.** Plain HTTP shows the password and the session to anyone who can read the network's traffic. On a
closed network that is no worse than today, while the manager's own ports are open anyway. It becomes the weak
point once those ports are closed. TLS needs a TLS library, and the tree has none:

- **The system's OpenSSL does not serve.** Ubuntu 20.04 has OpenSSL 1.1.1, and cpp-httplib, the library proposed
  below, asks for 3.0 or newer. Building against it would also need `libssl-dev`, the first package the build
  would need installed.
- **Mbed TLS can be bundled.** cpp-httplib supports it. The price is a much larger bundled tree.
- **A proxy in front** (stunnel, nginx) would do it without touching the build, but is one more program to
  install and configure on each machine.

I would start with plain HTTP and decide on TLS together with closing the ports. *Decided on 2026-12-01: plain
HTTP, with no TLS in the code, for the widest compatibility (decision 4).*

## The page

- **No build chain.** Plain HTML, CSS and JavaScript modules, written by hand and checked in. No Node, no package
  manager, no framework, nothing fetched. The graphs are drawn on a canvas, as Göz draws its own today.
- **Written for Firefox 75,** the browser Ubuntu 20.04 was released with, since an isolated machine may never
  have updated it. As far as I know everything the page needs is older than that; the trial should open it in
  the oldest browser a target really has.
- **The same views:** the sidebar with its filter, a service's page with tiles, state band and the three tabs,
  the manager's page, the network manager's page, and the service dialog.
- **Logic stays on the server where it can.** The CPU figure, for one, is already computed in C++
  (`StatusTable`). Less JavaScript means less code without tests.
- **The mark and the name** are yours to choose, as before. Reusing `goz.svg` and the name Göz is the obvious
  starting point, not a decision. *Decided: Göz's mark (2026-11-30) and the name Tepegöz (2026-12-01).*
- **The look, decided on 2026-11-30:** Göz's own dark theme in every browser, whatever the system's light or dark
  setting, picked from three mock-ups (the earlier light-and-dark palette, Göz's dark theme, and a tidied light and
  dark). Its colours are Göz's (`gui/process_views.py`), but for Unknown, lightened to `#bc8cff`, because the page
  writes states as coloured text. The header and the tabs sit on a bar like Göz's title bar. On a narrow window
  the tabs wrap onto a second row. The mark is in the header and is the browser tab's icon. It is the GUI's own
  `gui/goz.svg`, compiled into the program from there, so the two cannot drift apart. The page keeps the title
  "Tepegöz".

## The HTTP library

It has to be bundled as source, build offline with GCC 10 and no TLS library, and keep a response open for a
stream. Facts from each project's pages on 2026-11-27:

| Library | Licence | Form | Needs | Streams for server-sent events | Verdict |
|---|---|---|---|---|---|
| cpp-httplib | MIT | One header, 24,565 lines | Nothing; C++11 | Yes, documented with an example | **First choice** |
| CivetWeb | MIT | A few C files, about 25,000 lines | Nothing; C | Works, but is not documented; last release 2023 | Second choice |
| libwebsockets | MIT | A full library, about 490 files | Nothing with TLS off; C | Yes, with examples | Too large for this |
| uWebSockets | Apache 2.0 | Headers plus the uSockets library; no CMake files | uSockets | Not documented | More work to bundle |
| Crow | BSD 3-Clause | Headers | Asio, bundled separately | No, by its maintainers' word | Ruled out |
| Boost.Beast | Boost | Headers | Boost | It is a toolkit, not a server | Ruled out: Boost |
| Mongoose | GPLv2 or commercial | Two files | Nothing | Possible | Ruled out: licence |

About cpp-httplib:
- **Version:** 0.67.0 of 2026-11-18. It is in active development and its numbers are still 0.x, so its interface
  can change between versions. A bundled copy pins one.
- **Threads:** a pool of blocking workers, at least 8. Each open stream holds one worker for as long as the page
  is open, which suits a handful of viewers and is the reason for the limit on open streams.
- **How to bundle it:** as the one header. Its own CMake file picks up OpenSSL and zlib from the system when it
  finds them, so it is better left unused.

## Tests

- **The gateway:** GoogleTest, with a stand-in manager as `StatusClientTest` has one, and requests sent over a
  real socket. Login, the origin check, every request, the stream, and what happens when the manager does not
  answer.
- **A scenario:** `run_scenarios.py` gets one that asks the gateway over HTTP with Python's own `urllib`.
- **The page:** no automatic tests. Without Node or a browser driver there is nothing to run them with. It would
  be checked by eye against the stand-in, as most of Göz is today, where only the registry dialogs and the mark
  have tests.

## Against your goal

The goal you gave on 2026-11-18: the codebase in one language, with as few dependencies as possible.

| | Today | With the page |
|---|---|---|
| To look from another machine | Python 3.8 or newer, PyQt6 with its own Qt 6, pyzmq. On Ubuntu 20.04 also the pinned versions, a newer pip, `python3-distutils` and `libxcb-cursor0`. | A browser |
| On the manager's machine | Nothing extra | Nothing extra: the same binary |
| To build | Nothing installed; everything is bundled | Nothing installed; one more bundled header, and `libcrypt`, which the system has |
| Languages in the product | C++ and Python | C++ and JavaScript |
| Python in the repository | Göz 7,833 lines, its tests 749, `mock_publisher.py` 984, `run_scenarios.py` 1,153 | The two test tools, unless they are ported too |
| The PyQt6 licence question | Open | Gone once Göz is retired |

- **Dependencies:** this serves the goal better than the C++ rewrite would have. That one needed Qt 5 installed
  on every viewing machine and `qtbase5-dev` to build.
- **One language:** it does not get there. The C++ rewrite would have, for the product.
- **Windows:** a browser covers it with no extra work. The C++ rewrite left that as an open question.

## Cost and order of work

These are estimates. The C++ study's first estimate also grew once its trial was done.

| Step | What | Days |
|---|---|---|
| 0 | **Trial, done on 2026-11-30:** the library bundled on a branch, `tepegoz web` serving one page that shows the live status table. It answered whether the library builds as C++20 with our flags, how much the binary grows, and how the files are compiled in. | 1 |
| 1 | The gateway's frame, the login, the report stream, the service list and a service's page, read-only | 3 |
| 2 | Commands, and the network manager's page | 1.5 |
| 3 | Logs: the journal client, the manager's page, **Journal**, **cgroup PIDs**, a process's log, recording | 2 to 3 |
| 4 | The service dialog and the registry actions. This is the most intricate part of Göz. | 2 to 3 |
| 5 | Graph history and the wide view, the unit, the install, the documents, the scenario | 2 |
| 6 | Later and separate: the manager's ports closed to the network, an identity for the gateway, TLS if chosen. *The identity was done; the rest was decided against on 2026-12-01.* | 2 to 3 |

Steps 0 to 5 come to 11.5 to 13.5 days; with step 6, 13.5 to 16.5. Each step leaves something that works, and
Göz stays until the page can do everything it does.

Sizes I expect: 2,000 to 3,000 lines of C++ for the gateway with tests of about the same size, and 5,000 to
6,000 lines for the page.

## Risks

- **A new way in from the network.** An HTTP parser that anyone on the network can reach. The separate account
  limits what a flaw gives away; it does not remove the flaw.
- **The registry behind a web login.** Whoever has the password and `RemoteRegistration: true` can run a program
  as root. That is true of the open port today, without a password.
- **Two interfaces for a while.** Göz and the page shared the identity `GUI` until the gateway got its own, `WEB`,
  on 2026-11-30.
- **Old browsers.** An isolated machine can have the browser its system was installed with.
- **A page without tests.** More of the product would be checked by eye than today.
- **A library at version 0.x.** Bundling pins it; taking a newer one later can mean changes on our side.
- **Growth.** A web page invites features Göz never had. The plan above is Göz, no more.

## Decisions that are yours

Decided on 2026-11-30: 1 (go ahead now), 2, 3, 5 and 6; on 2026-12-01: 4, 7, 8 and 10, as each line says. 9
stands as built.

1. **Go or no, and when.** My recommendation: yes, starting with the trial, after the next release. *You started
   it on 2026-11-30.*
2. **Where it runs.** A second, unprivileged process (recommended), or inside the manager. *Decided on
   2026-11-30: the manager runs it as a child process, as `nobody`, on every address by default. See
   [Run by the manager](#run-by-the-manager).*
3. **Who has to log in.** Everyone, or only those who send commands and register. And one password, or one for
   viewing and one for control. *Decided: no password, a required name to see who did what.*
4. **Transport.** Plain HTTP first and TLS with step 6 (recommended), or TLS from the start, with Mbed TLS
   bundled or a proxy in front. *Decided on 2026-12-01: plain HTTP, as you asked for "maximum compatibility".
   Every browser opens it, with no certificate to install or warning to accept, and nothing is added to the
   build. No TLS in the code; a proxy in front stays possible without changing it.*
5. **Registering through the page.** Bound to `RemoteRegistration` (recommended), or a switch of its own.
   *Decided: bound to `RemoteRegistration`.*
6. **Recording logs.** A download in the browser, or files the gateway writes on the manager's machine.
   *Decided: the gateway records on the manager's machine, and the page downloads the files.*
7. **The change-over.** One release with both Göz and the page, or a switch in one release as the rename was.
   *Decided on 2026-12-01: both stay. Göz and the page ship together, with no release set for Göz to leave.*
8. **The name and the mark** of the page. *Decided: Göz's eye in the header and the browser tab (2026-11-30), and
   the name Tepegöz (2026-12-01).*
9. **The port.** 6672 would follow the others. *As built: 6672, which `Web: Port` changes.*
10. **Closing the manager's ports** to the network once the page is the way in. *Decided on 2026-12-01: they stay
    open. The system runs on closed networks, so the gain is not worth it, and Göz keeps working from other
    machines.*

## If this is picked up

- **Step 0 is done,** on the branch `feature/goz-web`: cpp-httplib 0.67.0 is bundled under
  `manager/third_party/cpp-httplib/` and recorded in `third_party/README.md`, the module is `manager/WebGateway/`,
  and `web` has joined the other commands in `HelperFunctions.cpp`.
- **Step 1 is done,** with start, stop and restart of step 2; see [Step 1](#step-1).
- **Two of the clients the gateway needs are built** (2026-11-30), with tests, but not used by it yet:
  - `manager/JournalClient`, the journal server's requests on 6670 and the parsing of their answers;
  - `manager/BrokerStatus`, the broker's status and events on 6669, with message rates and the last 500 events.
- **Steps 2 to 5 are done;** see [Steps 2 to 5](#steps-2-to-5). The page needs no systemd unit, since the manager
  runs it, and the installers and the usage guide cover it.
- **Check the library facts again** before taking a newer version. They are from 2026-11-27, and the library
  changes fast.
- **The stand-in for tests:** `StatusClientTest.cpp` has a `FakeManager` to start from. `gui/mock_publisher.py`
  speaks all five protocols and is the fastest way to look at a page without a manager.
- **The page is run by the manager** (2026-11-30); see [Run by the manager](#run-by-the-manager).
- **No decision is open:** the last four were settled on 2026-12-01.
- **Released in 0.3.0** (2026-12-01). An install with root and systemd was tried on a real Ubuntu 24.04 that
  day: the page's change to `nobody`, its records folder, and the registry refusing a change from another machine
  all worked. **Still not checked:** a real Ubuntu 20.04, the page in its Firefox 75, GPU figures, and a change
  through the registry from another machine with `RemoteRegistration: true`.
