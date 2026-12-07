# Usage guide

The complete reference for running Tepegöz, the process manager, and its monitor GUI, Göz. For the short version, see
[QUICKSTART.md](QUICKSTART.md). For how the parts fit together, see [ARCHITECTURE.md](ARCHITECTURE.md).

- [Installing](#installing)
- [Running the manager](#running-the-manager)
- [Command line](#command-line)
- [Configuration](#configuration)
- [How services are run](#how-services-are-run)
- [Monitor GUI](#monitor-gui)
- [Ports and network access](#ports-and-network-access)
- [Testing with TestServices](#testing-with-testservices)

## Installing

```bash
cmake -S manager -B build -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build -j
ctest --test-dir build
sudo cmake --install build
```

The build needs CMake 3.20 or newer and GCC 10 or newer. libzmq, cppzmq, cxxopts, fkYAML and GoogleTest come
with the source in `manager/third_party/`, so nothing is downloaded and the target machine needs no
ZeroMQ library.

`cmake --install` installs:

| Item | Path with prefix `/usr` | Notes |
|---|---|---|
| Manager | `/usr/bin/tepegoz` | |
| Configuration | `/etc/tepegoz/tepegoz.yaml` | Only if missing. An existing file is kept; if the new one differs, it is put next to it as `tepegoz.yaml.new`. |
| Registered services | `/etc/tepegoz/services.d/` | Made empty if missing. An existing folder is kept with its files. See [Registered services](#registered-services-servicesd). |
| Fallback configuration | `/usr/share/tepegoz/tepegoz.yaml` | Read when the file above is missing. |
| Log directory | `/var/log/tepegoz/TepegozLog/` | |
| systemd unit | `/usr/lib/systemd/system/tepegoz.service` | Enabled when installed as root on a running systemd. Not started by `cmake --install`; the [installers](#installers) start it. |
| Monitor GUI | `/usr/share/tepegoz/gui/`, launcher `/usr/bin/goz` | Needs Python with PyQt6 and pyzmq, which are not installed: see [What it needs](#what-it-needs). |
| Menu entry | `/usr/share/applications/goz.desktop`, icon `/usr/share/icons/hicolor/scalable/apps/goz.svg` | Göz in the desktop's application menu. |
| Test programs (tests built) | `/usr/bin/keepalive`, `/usr/bin/tpz_*`, `/usr/share/tepegoz/test-setup/` | See [Testing with TestServices](#testing-with-testservices). |

The paths are built into the manager and the unit when you configure, so set the prefix then rather than with
`cmake --install --prefix`. These cache variables change the install:

| Variable | Default | Meaning |
|---|---|---|
| `CMAKE_INSTALL_PREFIX` | `/usr/local` | Base of every path below. |
| `TEPEGOZ_CONFIG_DIR` | `<sysconfdir>/tepegoz/`: `/etc/tepegoz/` for `/usr`, `/usr/local/etc/tepegoz/` for `/usr/local` | Where the manager reads `tepegoz.yaml`. |
| `TEPEGOZ_LOG_DIR` | `<localstatedir>/log/tepegoz/`: `/var/log/tepegoz/` for `/usr`, `/usr/local/var/log/tepegoz/` for `/usr/local` | Parent of the `TepegozLog` directory. |
| `TEPEGOZ_SHARE_DIR` | `<prefix>/share/tepegoz/` | Fallback configuration, GUI and test setup. |
| `TEPEGOZ_BIN_INSTALL_DIR` | `bin` | Where the programs go. |
| `TEPEGOZ_CONFIG_SOURCE` | empty | The configuration file to install. Empty installs a starter with no services. |
| `TEPEGOZ_SYSTEMD_UNIT_DIR` | `<prefix>/lib/systemd/system` | Where the unit goes. |
| `TEPEGOZ_INSTALL_GUI` | `ON` | Installs the GUI and its launcher. |
| `TEPEGOZ_ENABLE_SERVICE` | `ON` | Enables the unit when installing as root on a running systemd. |
| `ENABLE_TEST` | `ON` | Builds the tests and installs the test programs. |
| `TEPEGOZ_PACKAGING` | `OFF` | Makes the [installers](#installers) with `cpack`. |
| `TEPEGOZ_PACKAGE_CONTACT` | `Tepegoz maintainers` | With `TEPEGOZ_PACKAGING`: the `.deb`'s Maintainer field, such as `Name <address>`. |

### Installers

A machine without the source or a compiler can install Tepegöz from one file. Two installers are made from the
same build, for Linux on the build machine's architecture:

| File | For | Install | Remove |
|---|---|---|---|
| `tepegoz_VERSION_amd64.deb` | Ubuntu and Debian | `sudo apt install ./tepegoz_VERSION_amd64.deb` | `sudo apt remove tepegoz`; `sudo apt purge tepegoz` also removes the configuration, the logs and the recordings |
| `tepegoz-VERSION-linux-x86_64.run` | Any Linux with systemd | `sudo sh tepegoz-VERSION-linux-x86_64.run` | `sudo sh /usr/share/tepegoz/uninstall.sh`, with `--purge` as above |

Both install the files of the table above, without the test programs. Then they:

- put `/etc/tepegoz/tepegoz.yaml` in place when there is none, keeping an existing one as `cmake --install`
  does;
- enable `tepegoz.service` and start it, or restart it when it runs an earlier version, which restarts its
  services too.

The manager then serves the [web page](#web-page). `apt` also installs what the `.deb` needs: `systemd`, and
the C and C++ libraries. The program has no other dependency. Göz's Python packages are not included: see
[What it needs](#what-it-needs).

The `.run` also takes these options:

- `--no-start`: install and enable the manager, but leave a running one as it is.
- `--root DIR`: install into another root, such as an image being prepared, with nothing enabled or started.
- `--list`: print the files it installs.

It refuses to install over the `.deb`, and the `.deb` over it.

Make both on the oldest system they are for, Ubuntu 20.04 for its targets, since the program needs that
system's C library or a newer one. There, GCC 10 is `g++-10`, beside the default GCC 9:

```bash
cmake -S manager -B build-package -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DENABLE_TEST=OFF \
      -DCMAKE_C_COMPILER=gcc-10 -DCMAKE_CXX_COMPILER=g++-10 -DTEPEGOZ_PACKAGING=ON
cmake --build build-package -j
cmake --build build-package --target installers
```

They are written to `build-package/installers/`, each with a `.sha256` file. The `package` target makes the
same two installers, but also leaves a `.json` that cpack writes to describe the `.run`'s files. The version is the project's at a
release tag. After it, the version adds the number of commits since the tag and the last commit, as in
`0.4.0+git31.1a2b3c4`, so a build of unreleased work is not taken for the release. Making the `.deb` needs
`dpkg-dev`; the `.run` needs nothing besides CMake.

## Running the manager

### As a systemd service

```bash
sudo systemctl start tepegoz
sudo systemctl stop tepegoz
sudo systemctl restart tepegoz          # stops every service and starts the manager again
sudo systemctl reload tepegoz           # reads a changed configuration without a restart
systemctl status tepegoz
journalctl -u tepegoz -f
```

The installed unit has these settings:
- **`Delegate=yes`:** the manager can create a cgroup for itself and for each service, on a machine with
  [cgroup version 2](#cgroup-version-2).
- **`KillMode=mixed`:** a stop sends SIGTERM to the manager alone, and the manager stops its services itself.
  Each service gets up to twice its `ForceKillTimeoutMs`.
- **`TimeoutStopSec=180`:** after 180 s, systemd kills whatever is still running.
- **`Restart=on-failure`:** systemd restarts the manager if it exits with an error or crashes. A manager that
  stops because its broker failed exits with 0, so it is not restarted.
- **`ExecReload`:** `systemctl reload` runs `tepegoz reload`. See
  [Reloading the configuration](#reloading-the-configuration). A refused reload makes `systemctl reload` fail.

### cgroup version 2

The manager gives each service with `CreateProcessGroup` a cgroup of its own, below the unit's. For that the
machine needs cgroup version 2 at `/sys/fs/cgroup`:

```bash
stat -fc %T /sys/fs/cgroup
```

`cgroup2fs` is version 2. `tmpfs` is version 1, or the two versions side by side.

Without version 2 the manager still runs every service, but none gets a cgroup. For each service the log has
`Failed to create cgroup directory` and `Starting directly...`, and then:
- **CPU and memory** read 0.
- **The GUI's cgroup PIDs tab** says the service runs without a cgroup.
- **A stop** reaches only the service's process group. A child that left the group keeps running: see *Stopping*
  under [How services are run](#how-services-are-run).

#### Ubuntu 20.04

Ubuntu 20.04 starts with the two versions side by side and gives the CPU and memory controllers to version 1.
The manager gets no cgroups there until the machine starts with version 2 alone:

1. In `/etc/default/grub`, add `systemd.unified_cgroup_hierarchy=1` to `GRUB_CMDLINE_LINUX`.
2. Run `sudo update-grub`.
3. Restart the machine, and check with the `stat` command above.

Other software on the machine that manages cgroups then has to work with version 2 as well; Docker does from
20.10. Check that first on a machine that runs more than the manager.

Ubuntu 20.04's first kernel, 5.4, has no `cgroup.kill` file, which came with Linux 5.14. There the manager kills
what is left in a service's cgroup one process at a time, from the cgroup's `cgroup.procs`. Nothing has to be
set for that.

### By hand

```bash
tepegoz                               # reads the installed configuration
tepegoz --config ./my.yaml            # reads this file, with no fallback
```

Without `--config`, the manager reads `TEPEGOZ_CONFIG_DIR/tepegoz.yaml`. If that file is missing, it
reads `TEPEGOZ_SHARE_DIR/tepegoz.yaml`. With `--config`, a missing file is an error. In every case it
also reads the `services.d` folder next to the file it read.

### Stopping

- **SIGTERM or SIGINT (Ctrl+C):** the manager stops every service, waits until they are gone, and exits with 0.
- **A second signal:** it exits at once, with 1, without waiting.

The manager also stops its services and exits with 0 if its message broker fails, because without the broker no
heartbeat or command can reach it.

### Startup checks

At startup, the manager logs the same problems that `validate` reports. A service with a missing executable
still fails when it is started. A dependency cycle stops the manager from starting at all.

### Logs

The manager writes its log in three places:
- **On the console (stderr).** Under systemd, this goes to the journal with the right priorities. On a terminal,
  warnings are yellow, errors red and debug lines dim; `NO_COLOR` turns the colours off.
- **In files:** `tepegoz_<date>_<time>.log` in `TEPEGOZ_LOG_DIR/TepegozLog/`. A file is continued in a new one
  at 100 MB. If the directory cannot be created, the manager logs to the console only.
- **The level:** `LogLevel` in the configuration sets the lowest level that is logged.

Lines about one service start with its name in brackets, for example `[server] pid 1234 exited with code 1`.
Services in `Pipe` mode have their output logged the same way: `[server] <the line it printed>`.

Each start of the manager begins its log with an eye, 15 lines of Braille characters, and then its version:
`TEPEGOZ VERSION: 0.4.0`. A console without UTF-8 or a Braille font shows the eye's lines garbled.

## Command line

`tepegoz [COMMAND] [OPTIONS]` (named `TepegozApp` in a build tree).

| Command or option | What it does |
|---|---|
| *(nothing)* | Runs the manager with the installed configuration. |
| `--config FILE`, `-c FILE` | Runs the manager with `FILE`. Also names the file for `validate` and `graph`. |
| `validate --config FILE` | Checks `FILE` and the `services.d` folder next to it: YAML syntax with line numbers, unknown keys, wrong values, reserved names, missing executables and folders, missing dependencies, duplicates, cycles, and the rules for registered services. Exits 1 if it finds a problem. |
| `graph --config FILE` | Prints the order in which the services of `FILE` and its `services.d` start. |
| `generate` | Writes `tepegoz.yaml` with every key documented, in the current folder. |
| `status` | Shows a live table, redrawn every second. See [The status table](#the-status-table). Ctrl+C leaves. |
| `status --once` | Prints the table once and exits. It follows the reports for a second first, so CPU has a figure. Exits with 1 if no report comes within 3 s. |
| `reload` | The running manager reads its configuration and `services.d` again and applies what changed. See [Reloading the configuration](#reloading-the-configuration). |
| `reload --no-wait` | Sends the reload and exits at once, with 0, or with 1 when the manager is not reachable. |
| `add NAME EXECUTABLE [ARG...]` | Registers a service with the running manager, which writes `services.d/NAME.yaml` and starts it. See [Registering services through the manager](#registering-services-through-the-manager). |
| `add NAME --from FILE` | Registers a service from a YAML file with the keys of one service. |
| `set NAME Key=Value...` | Changes single keys of a registered service; `--unset Key` removes one. |
| `replace NAME --from FILE` | Gives a registered service a whole new definition. |
| `remove NAME` | Removes a registered service, which stops. |
| `show NAME` | Prints a service's definition as YAML; where it is defined and how it runs go to standard error. |
| `list` | A table of every service: name, origin, state, pid, mark and file. |
| `--start NAME`, `-s NAME` | Starts `NAME` and the services in its `DependsOn`. Sets it to Auto, so it is restarted by its `RestartMode`. |
| `--kill NAME`, `-k NAME` | Stops `NAME` and sets it to Manual, so it stays stopped. |
| `--restart NAME`, `-r NAME` | Stops `NAME` and starts it again, with its dependencies started first. Sets it to Auto. |
| `--disable NAME`, `-d NAME` | Stops `NAME` and removes it from the manager until the manager restarts, or until a reload finds it in the configuration again. |
| `--kill all` | Stops every service and sets each to Manual. |
| `--start all`, `--restart all` | Stops every service, rebuilds all of them from the configuration last read, at startup or by the last applied reload (registered services included, as they were then), and starts every one, Manual ones included. Disabled services come back, and every definition that waited for a restart takes effect. |
| `--help`, `-h` | Lists the options. |

- **Where commands go:** `--start`, `--kill`, `--restart`, `--disable` and `reload` go to the manager on the
  same machine, through `tcp://localhost:5557`. `add`, `set`, `replace`, `remove`, `show` and `list` go to
  `tcp://localhost:6671`, or to the manager `--registry` names.
- **Checking the name:** the command line reads the manager's reports first. A name the manager does not have
  is not sent; the message lists the names it has.
- **Following the command:** after sending, the command line follows the reports for up to 10 s and prints what
  happened to each service, for example `viewer: Running, pid 4321`, `viewer: was not running` or
  `viewer: started, then stopped again; its log says why`.
- **Exit codes:**
  - 0: every service got where the command sends it;
  - 1: one failed, the name is unknown or longer than 31 bytes, or the manager did not take the command
    within 2 s;
  - 2: a service was not there after 10 s, such as one still waiting for its first heartbeat.
- **`--no-wait`:** sends the command and exits at once, with 0, without checking the name or following it.
- **Wrong command lines:** an unknown option, an option without its value, or an unknown command exits with 1
  and a message.

### The status table

```text
target-01 | 4 services: 2 running, 1 unhealthy, 1 stopped | GPU ok | 14:02:31
NAME              STATE        PID    UPTIME  CPU %    MEMORY  GPU %      VRAM  HEARTBEAT  RESTARTS
control_loop      Running    10003  02:14:05   27.4  214.1 MB      0       0 B  0.1s ago          2
sensor_fusion     Unhealthy  10005     05:12    8.1  140.2 MB     21  594.0 MB  3 missed          3
telemetry_bridge  Running    10006     31:05   15.2   61.4 MB      0       0 B  -                 0
vision_pipeline   Stopped        -         -      -         -      -         -  -                 5
```

- **The header line:** the machine, how many services are in each state, the GPU state, and the time of the
  report. When reports stop, it ends with `No report for N s`.
- **CPU %:** percent of one core over the last second, so 200 is two busy cores. It shows `-` until two
  reports of the same process have come.
- **GPU % and VRAM:** shown only when the manager samples the GPUs.
- **HEARTBEAT:** how long ago the last heartbeat came, or the missed beats in red. It shows `-` for a service
  without `CheckHealth`, or before its first heartbeat.
- **After the machine's time is set:** UPTIME is off by the change until the service's next start, and HEARTBEAT
  until its next heartbeat, since both come from the manager's wall-clock times. The manager's own timing of
  heartbeats, stops and restarts does not follow that clock.
- **Stopped services:** `-` for the process figures.
- **`*` after a name:** the service's new definition from a reload waits for its next start ("restart to
  apply"). A line under the table explains the mark when a service has it.
- **Colours:** the states are coloured on a terminal. `NO_COLOR`, `TERM=dumb` or output to a pipe turn them off.

## Configuration

The file is YAML with two parts: `Tepegoz` holds the manager's own settings, and `Services` lists the
programs to run. More services can be registered one per file, in the `services.d` folder next to it (see
[Registered services](#registered-services-servicesd)).

```yaml
Tepegoz:
  Mode: Auto
  LogLevel: Info

Services:
  - ProcessName: server
    ExecutablePath: /opt/app/bin/server
    # …more keys
  - ProcessName: other
    ExecutablePath: /opt/app/bin/other
```

- **Checks:** unknown keys, values of the wrong kind, and numbers outside their range are reported by
  `validate` and at startup. A number outside its range is clamped to the nearest limit.
- **Renamed keys:** `EnvironmentVariables` and `InheritParentEnvironment` were once spelled `EnviromentVariables`
  and `InheritParentEnviroment`. The old spellings still work, and `validate` and the startup check report them.
  A service that sets both spellings of one key is ignored.
- **Quoting:** a value with two spaces in a row must be quoted (`"a  b"`), because of the YAML reader in use.

### `Tepegoz`

| Key | Values | Default | Meaning |
|---|---|---|---|
| `Mode` | `Auto`, `Manual`, `Inherit` | `Inherit` | The `WorkMode` of every service that sets none. `Inherit`: such services are Manual. |
| `LogLevel` | `Verbose`, `Debug`, `Info`, `Warning`, `Error` | `Debug` | Lowest level that is logged. `Verbose` adds every message the broker forwards. |
| `RemoteRegistration` | `true`, `false` | `false` | Where services can be registered from through port 6671: `false`, this machine only; `true`, any machine that reaches the port. Read at startup only. See [Registering services through the manager](#registering-services-through-the-manager). |
| `Web` | a mapping, below | on | The [web page](#web-page) the manager runs. Read at startup only. |

`Web` holds:

| Key | Values | Default | Meaning |
|---|---|---|---|
| `Enabled` | `true`, `false` | `true` | `false`: the manager runs no web page. |
| `Listen` | an address of the machine | `0.0.0.0` | Where the page is served: `0.0.0.0` on every address, `127.0.0.1` on this machine only. |
| `Port` | 1 to 65535 | `6672` | The page's port. |
| `Hosts` | a list of names | none | More names browsers reach the machine by, such as an alias it has in DNS. Its own name, its addresses and the names DNS gives those addresses, such as its full name, are always accepted. A request that names another host is refused, against DNS rebinding, with a page that lists the accepted names. |
| `Records` | a folder, or `""` | `/var/lib/tepegoz/records` | Where recordings of logs go, a folder for each. The manager makes it and gives it to the page's account. `""` turns recording off. |

### `Services`

Each entry is one service. `ProcessName` and `ExecutablePath` are required; everything else is optional.

| Key | Default | Meaning |
|---|---|---|
| `ProcessName` | (required) | The service's name, used in commands, logs, `DependsOn` and heartbeats. Not `pm`, `all`, `BPM`, `PMC`, `GUI` or `WEB`, and no `/`. At most 31 bytes, or commands cannot name it. |
| `ExecutablePath` | (required) | Absolute path of the program. |
| `Enabled` | `true` | `false` keeps the entry in the file but ignores it completely. |
| `Args` | none | The arguments. A list (`[--port, 9000]`) keeps an argument with spaces whole; a text (`--port 9000`) is split at spaces. |
| `Cwd` | the manager's | Working directory. |
| `WorkMode` | from `Mode` | `Auto`: started with the manager and restarted by `RestartMode`. `Manual`: waits for a start command. |
| `DependsOn` | none | Services that start before this one, by `ProcessName`. |
| `RestartMode` | `OnFailure` | `Never`, `OnFailure`, `Always` or `UnlessStopped`. See [Restarts](#restarts). |
| `MaxRestarts` | `5` | Restarts in a row before the manager gives up (0–1000). |
| `RestartDelayMs` | `1000` | Wait after an exit before the first restart. |
| `BackoffMultiplier` | `2.0` | Each further restart in a row waits this many times longer (1.0–10.0), at most 5 minutes. |
| `RestartResetMs` | `60000` | A run at least this long starts the count of restarts in a row again. |
| `ForceKillTimeoutMs` | `10000` | Wait after SIGTERM before SIGKILL (at least 1000). |
| `CheckHealth` | `false` | The service sends heartbeats, and missing ones mark it Unhealthy. |
| `GracePeriodMs` | `5000` | After a start, heartbeats are not checked for this long. |
| `HeartbeatPeriodMs` | `1000` | How often the service sends a heartbeat. |
| `MissedHeartbeatThreshold` | `5` | Heartbeat periods without one before the service is Unhealthy (1–1000). |
| `StdioMode` | `Inherit` | Where stdout and stderr go: `Inherit`, `Pipe`, `File` or `NullDevice`. See [Output](#output). |
| `StdioFilePath` | `/tmp/output.txt` | The file, with `StdioMode: File`. Its folder must exist. |
| `StdioAppend` | `false` | With `File`: add to the file instead of starting it again at each start. |
| `InheritParentEnvironment` | `true` | `true`: start with the manager's environment. `false`: start with an empty one. |
| `EnvironmentVariables` | none | Variables to set: a mapping (`NAME: value`) or a list of `NAME=value` texts. |
| `UseDisplay` | `false` | Sets `DISPLAY` and `XAUTHORITY`, for a program that opens windows. |
| `Display` | `":1"` | The `DISPLAY` value, with `UseDisplay`. |
| `XAuthority` | `/home/user/.Xauthority` | The `XAUTHORITY` value, with `UseDisplay`. |
| `CreateProcessGroup` | `true` | Gives the service a cgroup of its own, for CPU and memory figures and a complete stop. |

### Registered services (`services.d`)

A service can also have a file of its own in the `services.d` folder next to the configuration file the manager
read: `/etc/tepegoz/services.d/` with prefix `/usr`, or the share directory's when the manager fell back to
the copy there. `cmake --install` makes the folder empty if it is missing, and keeps an existing one.

```yaml
# /etc/tepegoz/services.d/viewer.yaml
ProcessName: viewer
ExecutablePath: /opt/app/bin/viewer
DependsOn: [server]
```

- **One service per file:** the file is a mapping with the keys of one `Services` entry, and it is named
  `<ProcessName>.yaml`.
- **Order:** the files are read in file name order, and their services come after those of the main file.
  `DependsOn` works both ways between the two.
- **Otherwise an ordinary service:** `Enabled: false`, the `Mode` default and every check apply as in the main
  file.
- **Ignored without a word:** subfolders, names that start with a dot, and names that do not end in `.yaml`
  (`.YAML` included). A missing folder is no problem either.
- **Problems:** `validate` and the startup check report a file that is not valid YAML, is not a mapping, has a
  `ProcessName` other than its file name, or names a service the main file already has, enabled or not (the main
  file's service is used). A file that cannot be read is reported too. Such a file is skipped, and everything
  else is loaded.
- **When the folder is read:** at startup and on every reload, like the main file. `validate --config FILE` and
  `graph --config FILE` read the folder next to `FILE`.
- **Written by the manager too:** the manager writes and deletes these files itself when it is asked to register,
  change or remove a service. See [Registering services through the manager](#registering-services-through-the-manager).

### Reloading the configuration

`tepegoz reload` (or `systemctl reload tepegoz`) makes the running manager read its
configuration file and its `services.d` folder again, and touch only what changed. It works service by service,
by `ProcessName`:

| The service | What the reload does |
|---|---|
| New: in the configuration, not in the manager | Adds it and starts it by its work mode, as at startup, in dependency order. |
| Gone: no entry in the main file and no file in `services.d`, or `Enabled: false` | Stops it and removes it, as `--disable` does. |
| Present, but its new definition cannot be read | Keeps it exactly as it is, running or not, and logs the problem. |
| Changed | Keeps it running with its old definition. The new one waits for its next start, whatever starts it. |
| Unchanged | Leaves it alone: same pid, same restart count, same start time. |

- **What a change is:** the service's own keys and values. Comments, the order of the keys, the layout of the
  file and a move between the main file and `services.d` with the same keys are no change.
- **Cannot be read:** a file in `services.d` that is skipped for a problem (see
  [Registered services](#registered-services-servicesd)), or an entry the manager ignores, such as one without
  `ExecutablePath`. An entry whose `ProcessName` itself cannot be read could be any service, so while there is
  one, no service is removed.
- **Restart to apply:** a changed service is marked until its new definition takes effect, with `*` in
  `status`. The new definition takes effect at the service's next start: `--start`, `--restart`, an automatic
  restart, or `--start all`. Taking effect starts and stops nothing by itself, and a service stopped with
  `--kill` stays stopped. It brings its own `WorkMode`, except that `--start` and `--restart` still make the
  service Auto.
- **Refused as a whole:** the manager logs an error and changes nothing when the main file cannot be opened or
  is not valid YAML, its top level is not a mapping or its `Services` is not a list, the `services.d` folder
  exists but cannot be listed, or the new configuration has two services of the same name or a dependency
  cycle. A folder that cannot be listed is never taken for an empty one.
- **`Tepegoz` settings:** `LogLevel` takes effect at once. A changed `Mode` applies to services the
  reload adds from then on, and to new definitions when they take effect; running services keep their work mode.
- **Disabled services:** one removed with `--disable` comes back on a reload if the configuration still has it.
- **After the reload:** `--start all` builds from the configuration this reload read.
- **What the command prints:** whether the reload was applied or refused, how many services were added,
  removed, changed, kept and unchanged, and the names the health reports show: the added and removed ones, and
  the ones that wait for a restart. The manager's log names every service.
- **Exit codes:** 0 when applied, also when nothing changed; 1 when refused or the manager is not reachable;
  2 when no answer comes within 10 s. `--no-wait` only sends the reload, and the manager does not answer it: 0
  once it is sent, 1 when the manager is not reachable.

### Registering services through the manager

The manager also takes requests to register a service, to change or remove a registered one, and to show what it
has, on port 6671. For a change it checks the request, writes the service's file in `services.d`, and reloads. The
command line's commands below send these requests, and so does the GUI (see
[Registering services in the GUI](#registering-services-in-the-gui)); the
[architecture document](ARCHITECTURE.md#service-registry-port-6671) has the protocol, for other clients.

```bash
tepegoz add camera /opt/cam/bin/server -- --port 8080
tepegoz set camera MaxRestarts=3 Display=:1
tepegoz show camera > camera.yaml       # edit camera.yaml, then:
tepegoz replace camera --from camera.yaml --restart
tepegoz list
tepegoz remove camera
```

| Command | What the manager does |
|---|---|
| `add NAME EXECUTABLE [ARG...]` | Registers a new service: writes `services.d/NAME.yaml` and reloads, so the service starts by its work mode. The words after `EXECUTABLE` are its `Args`. With `--no-start` it is registered but held until `--start NAME`. |
| `add NAME --from FILE` | The same, with the keys of the service from a YAML file, such as one `show` printed. |
| `set NAME Key=Value...` | Sets single keys of a registered service; `--unset Key` removes one. |
| `replace NAME --from FILE` | Gives a registered service a whole new definition. |
| `remove NAME` | Deletes a registered service's file and reloads, which stops the service and removes it. |
| `show NAME` | Prints one service's definition as YAML. |
| `list` | Lists every service with where it is defined and how it runs. |

How the command line reads what you type:
- **Arguments of the program:** every word after `EXECUTABLE` is one argument. A word that starts with `-` would be
  taken for an option, so put such words after `--`: `add camera /opt/cam/bin/server -- --port 8080`.
- **More keys:** `add` takes `--set Key=Value`, as often as needed: `--set StdioMode=Pipe --set 'DependsOn=[server]'`.
  With `--from`, a `--set` key replaces the file's.
- **Values:** in `Key=Value` the value is read as YAML. `MaxRestarts=3` is a number, `CheckHealth=false` a
  boolean, `null` or `~` YAML's null, `'Args=[--port, 9090]'` a list and `'EnvironmentVariables={MODE: fast}'` a
  mapping. Any other value is the text exactly as typed, with its spaces, `#`, `:` and `=`: `Display=:1`,
  `'Cwd=/opt/x y'`, `'Title=a # b: c'`. Quotes make a text of anything: `'Display="1"'`. The command line refuses
  a value it cannot read rather than guess: an empty one (`Cwd=`; write `'Cwd=""'` for an empty text, or
  `--unset Cwd`), a quote that does not close at the end, and a list or mapping that does not end with its `]` or
  `}`. A key given twice is refused too.
- **Paths:** a relative `EXECUTABLE`, such as `./bin/server` or `bin/server`, is made absolute from the current
  folder before it is sent, and `--from FILE` is read from the current folder. A bare program name such as
  `sleep` is sent as it is, and the manager's check decides. Other paths, such as `Cwd`, are sent as typed.
- **The editing round trip:** `show NAME` prints exactly the YAML of the definition on standard output, and where
  it is defined and how it runs on standard error, so `show NAME > FILE`, an edit, and
  `replace NAME --from FILE` work. For a registered file that is skipped, `show` prints the file's text, so that
  it can be repaired the same way.
- **`--dry-run`:** `add`, `set`, `replace` and `remove` check the request and write nothing. `add`, `set` and
  `replace` print the YAML that would be written on standard output and the rest on standard error, so
  `add camera /opt/cam/bin/server --dry-run > camera.yaml` gives a file to edit and `add camera --from`.
- **The `list` table:** `NAME ORIGIN STATE PID MARK FILE`. `ORIGIN` is `main` or `registered`. `STATE` is the
  state the manager reports, `Disabled` for a service it does not have (`Enabled: false`, or `--disable`), and
  `Skipped` for a registered file it skipped. `*` in `MARK` means restart to apply; `!` means the file is skipped,
  and a line under the table gives the problem.
- **`--json`:** `show` and `list` print the manager's answer, one JSON object, as it came.
- **Another machine:** `--registry HOST`, `HOST:PORT` or `tcp://HOST:PORT` sends to a manager with
  `RemoteRegistration: true`. Paths are checked on the manager's machine.
- **What is printed:** the manager's message, such as `'camera' is registered and starts`, and the file. A
  refusal prints `Refused:` with the message on standard error, then each problem on a line of its own.
- **Exit codes:** 0 when done, a dry run included; 1 when refused, not understood, the command line is wrong, or
  the manager is not reachable; 2 when no answer comes within 10 s. These commands always wait for the answer.

What the manager does with a request:
- **Checked first, written only when valid:** the manager builds the configuration the request would make, in
  memory, and checks it as `validate` does, including the executable and the folders on its own machine. It
  refuses the request when that would add a problem: a missing executable, an unknown key, a dependency on a
  service that does not exist, a cycle. Problems the configuration has already, in other services, do not block
  a request. A refused request writes nothing.
- **Names:** a registered service's name is also its file name: 1 to 31 letters, digits, `_`, `-` and `.`, not
  starting with a dot, and not `pm`, `all`, `BPM`, `PMC`, `GUI` or `WEB`. A name the main file or `services.d` has
  already cannot be added.
- **Only registered services change:** services of the main file can be shown and listed. Changing or removing
  one needs an edit of the main file.
- **A changed service:** as after a reload, a running service keeps running and is marked "restart to apply".
  With `--restart` it restarts at once. A stopped service with `--restart` takes its new definition at once and
  stays stopped.
- **Removing a needed service:** refused while enabled services name it in `DependsOn`, unless `--force`. Those
  services keep running, and their next start misses the dependency.
- **The file:** written from the checked definition as plain YAML with `ProcessName` first, through a temporary
  dot file that is renamed into place. `replace` and `set` rewrite the file, so comments in a file written by
  hand are lost.
- **The whole configuration is reloaded:** a request also applies other changes made to the files, as `reload`
  would. If that reload is refused, the manager puts the file back as it was.
- **Where requests come from:** port 6671 listens on 127.0.0.1 only. With `RemoteRegistration: true` it
  listens on every interface. The port has no authentication and the manager runs as root, so whoever can send to
  it can make the manager run any program as root: with the default, any user of the manager's machine; with
  `RemoteRegistration: true`, any machine that reaches the port. Keep the default unless a firewall admits only
  trusted machines. The setting is read at startup only, and the manager logs where the port listens.

## How services are run

### Starting

1. **Start order:** with `Mode: Auto` (or `WorkMode: Auto`), the manager starts services one at a time, in
   `DependsOn` order. It does not wait for a service to be healthy, but the next one waits while one ahead of it
   in the order is still in its grace period.
2. **Grace periods hold up later services:**
   - The grace period of `GracePeriodMs` applies after every start, with or without `CheckHealth`.
   - While a service is in its grace period, or being stopped, every Auto service after it in the order waits.
     That covers their starts, their automatic restarts and their stops for missed heartbeats.
   - Keep grace periods short for services early in the order.
3. **Child setup:** the program runs in a process group of its own. The child then enters the working directory,
   joins its cgroup `task_<ProcessName>` (with `CreateProcessGroup`), sets up its output and environment, and
   runs the program.
4. **Odd cases:**
   - A working directory that cannot be entered is reported, but the program still starts.
   - A child that cannot join its cgroup exits with code 1.
   - A program that cannot be run exits with code 127.

`--start` and `--restart` also start the services in the `DependsOn` of the named one, but not their own
dependencies. Stopping or losing a service does not stop the services that depend on it.

### States

| State | Meaning |
|---|---|
| Unknown | Never started (for example a Manual service). |
| Starting | Started, with `CheckHealth`, and no heartbeat yet. |
| Running | Running; with `CheckHealth`, its heartbeats arrive. |
| Unhealthy | Running, but its heartbeats stopped. |
| Stopped | Not running. |

### Restarts

| `RestartMode` | Restarted after |
|---|---|
| `Never` | Nothing. |
| `OnFailure` | A failure: an exit code other than 0, a crash by a signal other than SIGTERM, SIGINT, SIGHUP or SIGPIPE, or a stop for missed heartbeats. An exit whose status was lost is not a failure, and neither is an exit during any other stop the manager began, even one that SIGKILL ended. |
| `Always`, `UnlessStopped` | Any exit, and missed heartbeats. (The two behave the same.) |

- **Stop commands win:** in every mode, a stop command (`--kill`, the GUI's Stop) keeps the service stopped.
- **Restarts in a row:** the first restart waits `RestartDelayMs`. Each further one waits `BackoffMultiplier`
  times longer, at most 5 minutes. After `MaxRestarts` restarts in a row, the manager logs `Not restarting` and
  leaves the service stopped.
- **Missed heartbeats count too:** stops for missed heartbeats use up the same `MaxRestarts`. Once it is used
  up, an Unhealthy service is no longer stopped: it stays running and Unhealthy.
- **Starting the count again:** a run that lasts `RestartResetMs` or longer resets the count, and so does a start
  command.
- **What the count shows:** the restart count in `status` and the GUI counts every restart, the ones you asked
  for included.

### Stopping

1. **SIGTERM:** the manager sends SIGTERM to the service's whole process group.
2. **SIGKILL:** after `ForceKillTimeoutMs`, it logs the warning `Graceful shutdown failed`, sends SIGKILL to
   the group and kills whatever is left in the service's cgroup.
3. **Giving up:** if processes remain after another `ForceKillTimeoutMs`, it logs `Force shutdown failed`.

A stop is complete when the service's main process has exited and its process group is empty.

A child that left the process group, for example with `setsid()`, is reached only through the cgroup. That child
gets SIGKILL without a SIGTERM first, and without a cgroup it survives the stop.

When the main process exits by itself, whatever it left behind gets the same treatment: SIGTERM to what remains
of its process group, SIGKILL after `ForceKillTimeoutMs`, and a kill of whatever is left in its cgroup. The service
shows as Stopped meanwhile. It is restarted, or started by a command, only once those processes are gone.

### Health checks

With `CheckHealth: true`, the service must send heartbeats through the manager's message broker:
- **Socket:** a ZeroMQ DEALER whose identity is the service's `ProcessName`, connected to `tcp://localhost:5557`.
- **Message:** two frames: `BPM`, then anything; the content is ignored.
- **Rate:** one message every `HeartbeatPeriodMs`.

```cpp
zmq::socket_t socket{context, zmq::socket_type::dealer};
socket.set(zmq::sockopt::routing_id, "server");          // its ProcessName
socket.connect("tcp://localhost:5557");
socket.send(zmq::str_buffer("BPM"), zmq::send_flags::sndmore);
socket.send(zmq::str_buffer("alive"), zmq::send_flags::dontwait);
```

```python
socket = zmq.Context.instance().socket(zmq.DEALER)
socket.setsockopt(zmq.IDENTITY, b"server")                # its ProcessName
socket.connect("tcp://localhost:5557")
socket.send_multipart([b"BPM", b"alive"])
```

How the manager counts:
1. **Grace period:** for `GracePeriodMs` after a start, nothing is checked.
2. **Missed beats:** after that, it counts the heartbeat periods since the last heartbeat. Before the first
   heartbeat, it counts from the start, not from the end of the grace period.
3. **Unhealthy:** when the count reaches `MissedHeartbeatThreshold`, the service turns Unhealthy.
4. **What happens next:**
   - With `OnFailure`, `Always` or `UnlessStopped`, the manager stops the service and restarts it.
   - With `Never`, it stays Unhealthy and running.

So a service must send its first heartbeat within whichever is longer: `GracePeriodMs`, or
`MissedHeartbeatThreshold × HeartbeatPeriodMs`, counted from its start. Otherwise it turns Unhealthy and is
restarted. Give a slow starter a long enough `GracePeriodMs`.

### Output

| `StdioMode` | stdout and stderr go to |
|---|---|
| `Inherit` | The manager's own output. Under systemd, each service gets a journal stream of its own, so `journalctl` and the GUI show its lines under its name and pid. |
| `Pipe` | The manager's log, one line at a time, as `[name] line`. Text without a newline is logged once 1024 bytes of it have gathered. |
| `File` | `StdioFilePath`, started again at each start unless `StdioAppend` is set. Every service without its own path shares `/tmp/output.txt`. |
| `NullDevice` | Nowhere. |

### Environment and display

The variables are set in this order:
1. The service starts with the manager's environment, or with an empty one if `InheritParentEnvironment` is
   `false`. An empty environment also has no `PATH`.
2. `UseDisplay` adds `DISPLAY` and `XAUTHORITY`.
3. `EnvironmentVariables` adds its variables.

### Resource figures

- **CPU and memory:** read from the service's cgroup, so they need `CreateProcessGroup`, a manager allowed to
  create cgroups (the installed unit, run as root) and [cgroup version 2](#cgroup-version-2) on the machine.
  Without a cgroup, both read 0.
- **GPU memory and use:** sampled through the NVIDIA driver (NVML) once a second, for the main process, its
  process group and its cgroup. Without the driver, the GUI shows "GPU unavailable".

## Monitor GUI

The monitor GUI is called Göz, "eye", and its launcher `goz`. Its mark, an eye, is the window's icon and stands
next to its name in the title row. Installed, Göz is also in the desktop's application menu.

### What it needs

Python 3.8 or newer with PyQt6 6.7 or newer and pyzmq, on Linux or Windows. `cmake --install` installs Göz but
not these:

```bash
python3 -m pip install --user PyQt6 pyzmq
```

`--user` installs for the user who runs the command, so every user who starts Göz needs it.

#### Ubuntu 20.04

Ubuntu 20.04 has Python 3.8 and pip 20.0.2, and the command above does not work there.

- **The versions:** PyQt6 6.7.1 is the newest PyQt6 that runs on Python 3.8. `requirements-py38.txt`, in `gui/`
  and installed in `/usr/share/tepegoz/gui/`, names the four packages in the versions that fit.
- **pip:** Ubuntu's own pip cannot read these package files and answers `No matching distribution found for
  PyQt6`. It takes pip 20.3 or newer; 25.0.1 is the newest for Python 3.8.
- **Two system packages:** to open a window, Qt 6.7 needs `libxcb-cursor0`, and on Python 3.8 pip needs
  `python3-distutils`. An Ubuntu desktop installs neither by itself. Without the first, Göz stops when it
  starts, with a message from Qt that names the package; without the second, pip stops with `No module named
  'distutils.cmd'`.

With a network (`python3-pip` brings `python3-distutils`):

```bash
sudo apt install libxcb-cursor0 python3-pip
python3 -m pip install --user --upgrade pip
python3 -m pip install --user -r /usr/share/tepegoz/gui/requirements-py38.txt
```

Without a network, fetch the package files on a machine that has one, from the source folder. That machine
needs Python with pip 20.3 or newer and can run another system, Windows included:

```bash
python3 -m pip download --dest goz-packages --only-binary=:all: --python-version 3.8 --implementation cp \
    --platform manylinux_2_28_x86_64 --platform manylinux2014_x86_64 -r gui/requirements-py38.txt pip==25.0.1
```

That puts five files, 86 MB together, in `goz-packages`. Carry the folder to the Ubuntu 20.04 machine and
install from it there:

```bash
python3 goz-packages/pip-25.0.1-py3-none-any.whl/pip install --user --no-index --find-links goz-packages \
    -r /usr/share/tepegoz/gui/requirements-py38.txt
```

This runs the carried pip straight from its file, so the machine's own pip does not matter. The two system
packages have to be carried as well, when the machine lacks them: `apt download libxcb-cursor0
python3-distutils` on an Ubuntu 20.04 machine with a network gives their two files, and `sudo dpkg -i` installs
them. `libxcb-cursor0` is in Ubuntu's `universe` archive.

### Starting it

```bash
goz                                  # installed launcher, manager on this machine
goz --host 10.0.0.5                  # a manager on another machine
python3 gui/goz.py --host 10.0.0.5   # straight from the source folder
```

When PyQt6 or pyzmq is missing, `goz` says so and prints the command that installs them on that machine.

| Option | Default | Meaning |
|---|---|---|
| `--host HOST` | `127.0.0.1` | The manager's machine; the default host of the five endpoints below. |
| `--sub ENDPOINT` | `tcp://HOST:6667` | The manager's health reports. |
| `--dealer ENDPOINT` | `tcp://HOST:5557` | Commands, through the broker. |
| `--network ENDPOINT` | `tcp://HOST:6669` | The broker's status. |
| `--journal ENDPOINT` | `tcp://HOST:6670` | The journal server: the logs. |
| `--registry ENDPOINT` | `tcp://HOST:6671` | The service registry: registering, changing and removing services. |

The **Connection** button in the toolbar shows a **HOST** field, so you can switch machines without restarting
the GUI. Type the manager's machine, a name or an address, and press Enter or **Reconnect**. It goes into all five
endpoints, each keeping its port, and the GUI reconnects. A pasted endpoint or `host:port` works too; only its host
is used.

The window does not show or edit the five endpoints. A port of their own, or an endpoint on another machine, is
set with the options above when the GUI starts. When the endpoints are on different machines, HOST is empty, and
**Reconnect** with HOST empty reconnects to them as they are.

### The window

- **Title bar:** the window has no system title bar; the toolbar takes its place. Drag the toolbar to move the
  window, double-click it to maximize or restore the window, and use the buttons at its right end to minimize,
  maximize or close it. The window's edges resize it.
- **Toolbar:**
  - the feed state: **Live** while reports arrive, **Waiting for data…** before the first one, and
    **No data for N s** when they stop;
  - the manager's machine; hovering over it lists the five endpoints;
  - the **Network** pill: how many are connected to the broker, red when the broker's status stops coming;
  - the **GPU** pill;
  - **Record logs**, which reads **● Recording · N** while N services are recorded (see
    [Recording logs](#recording-logs));
  - **Connection**.
- **Sidebar:** the manager (**tepegoz**), its **network manager** (the broker), then every service
  with a dot for its state and its CPU use. An amber `*` after a name marks a service that waits for a restart
  to apply its new definition, as `*` does in `status`; hovering over the row says so. The filter box narrows
  the list. Right-click a service for **Start**, **Stop** and **Restart**, which ask for confirmation like the
  buttons on its page, and for **Edit…**, **Duplicate…** and **Remove…**; right-click anywhere in the list for
  **Add service…**, which is also the button under the list. See
  [Registering services in the GUI](#registering-services-in-the-gui).
- **A service's page:**
  - its state and pid, **restart to apply** next to the state while a new definition waits for the service's
    next start (hover over it for what that means), and **Start**, **Stop** and **Restart** (each asks for
    confirmation);
  - where the service is defined: **Defined in the main file** or **Registered**, with the file, and
    **Edit…**, **Duplicate…** and **Remove…**;
  - tiles for CPU (percent of one core), memory, GPU, VRAM, missed beats and restarts;
  - a band of its states over the last 15 minutes;
  - three tabs:
    - **Graphs**: its CPU, memory, GPU and VRAM over time. **Pop out** opens them in a larger window comparing
      services.
    - **cgroup PIDs**: the processes in its cgroup on the manager's machine, with their memory and command
      line. Double-click one to open that process's log in a window of its own. The line above the table
      says why it is empty: the service is not running, it runs without a cgroup, or the journal server does
      not answer.
    - **Journal**: the service's log.
- **The manager's page:** `systemctl status` of its unit, and its own log.
- **The network manager's page:**
  - tiles for connections, messages forwarded per second, messages not delivered and messages rejected;
  - a table of everything connected to the broker, services and other processes alike, with its address, how
    long it has been connected, its messages, their rate and when it last sent one. Services that never
    connect are not listed: a service need not use the broker;
  - the broker's events, newest first.

### Commands

**Start**, **Stop** and **Restart**, on a service's page or in its sidebar menu, behave like `--start`, `--kill`
and `--restart`. The manager answers accepted or refused, and the status bar shows the answer:
- **Each command on a new connection:** the GUI connects to the broker afresh for each command. So a command
  arrives even when another GUI is open, or when a firewall dropped the GUI's idle connection.
- **No answer:** a command the manager has not answered within 10 s is reported in the status bar; it may not
  have arrived.
- **Several GUIs:** each gets the answers to its own commands, except when two send at the same moment.

### Registering services in the GUI

The GUI registers, changes and removes services through the manager's service registry (see
[Registering services through the manager](#registering-services-through-the-manager)). It asks the registry
what is registered every 5 seconds, and again after each change it makes.

| Action | Where | For | What it does |
|---|---|---|---|
| **Add service…** | The button under the sidebar; the sidebar's menu | A new service | Opens the service dialog, empty. |
| **Edit…** | A service's page; its sidebar menu | Registered services | Opens the dialog filled from the service's definition. **Save** replaces it. |
| **Duplicate…** | A service's page; its sidebar menu | Any service | Opens the dialog filled from the service's definition, without a name. |
| **Remove…** | A service's page; its sidebar menu | Registered services | Asks for confirmation, naming the service and its file, then removes it. |

The service dialog:
- **Up front:** the name, the executable, the arguments on one line, the working folder, and **Start it now**
  (on by default; off registers the service and holds it until you start it). Edit has **Restart now to apply**
  instead, off by default.
- **Arguments:** split as a shell splits them: quote an argument that has spaces (`--title 'Front door'`).
- **Advanced:** fold it open for the work mode, the restart mode and its numbers, the health check and its
  numbers, the output and its file, the dependencies (ticked from the services the manager has), and the
  environment variables (a table of names and values). A field left empty, or at **Default**, is not written,
  so the manager's default applies; the field shows the default.
- **Paths:** typed, because the manager checks them on its own machine. **Browse…** shows only when the manager
  runs on the GUI's machine, under Linux.
- **Check:** asks the manager whether it would take the service, and shows the file it would write, or its
  problems. Nothing is written.
- **Register** (Edit: **Save**): sends the change. A refused change keeps the dialog open: the manager's answer
  shows under the fields, and each problem that names a field shows under that field. An accepted change closes
  the dialog, and the status bar says what the manager did, such as "'camera' is registered and starts".
- **Edit keeps what the form does not show:** keys the dialog has no field for, such as `UseDisplay` or
  `CreateProcessGroup`, are listed at its top and sent back as they are. A field you do not change is sent back
  as it was written, so an edit that changes nothing leaves the service unchanged.
- **Restart to apply:** a changed service that runs keeps running with its old definition and is marked
  **restart to apply** until its next start. **Restart now to apply** restarts it at once instead.
- **Removing a needed service:** when other services name it in `DependsOn`, the manager refuses, and the GUI
  lists them and offers **Remove anyway**. Those services keep running, and their next start misses it.

When the registry does not answer, every one of these actions is greyed out, and its tooltip says why: the
manager is older than the registry, or it runs on another machine without `RemoteRegistration: true`. The rest
of the GUI works as before.

### Logs in the GUI

The GUI reads every log through the manager's journal server on port 6670. The manager runs `journalctl` (or
`systemctl status`) on its own machine and sends back what it prints, so the logs show wherever the GUI runs:
- **First and later reads:** the first read shows the newest 50 lines. Later reads, every 2 seconds, fetch only
  the lines added since, so none are skipped.
- **An older manager:** a manager from before the journal server does not answer. If it runs on the GUI's own
  machine, the GUI reads the journal there itself, as it did before.
- **cgroup PIDs:** the same server lists the processes in each service's cgroup, read from `/sys/fs/cgroup`
  and `/proc` on the manager's machine. A manager from before this gives no list; on the GUI's own machine the
  GUI then reads the cgroups itself.

### Recording logs

**Record logs** in the toolbar records services' logs into files on the GUI's machine:
1. Tick the services. The one on show starts ticked.
2. Pick the folder. It is `GozLogs` in your home folder until you pick another, and it is made if
   missing.
3. Press **Record**. Each service gets a file of its own, `<service>_<date>_<time>.log`, with the lines its
   journal gets from that moment on, by the manager's clock, as `journalctl -o short-iso` prints them.
4. Press **Stop**. The GUI reads each journal once more, so the files hold everything up to the stop.

While it records:
- the dialog shows each file and its line count, and can be closed; the toolbar button opens it again;
- the ticks and the folder stay as they were; to change them, stop and record again;
- a service that restarts goes on in the same file;
- if the journal server stops answering, the lines it misses are fetched once it answers again, as long as the
  journal still holds them;
- the GUI must stay open: closing it ends the recording, with the lines read up to then.

### Trying the GUI without a manager

`gui/mock_publisher.py` acts as a manager with seven fake services, on the same ports. It publishes
reports, answers commands, serves broker status and logs, and answers the service registry from services it
keeps in memory: six are the main file's, and `map_server` is registered, with `path_planner` depending on it. A
service added in the GUI joins the reports, a changed running one is marked "restart to apply", and a removed
one leaves. Its checks only stand in for the manager's: every absolute path exists, except one whose file name
starts with `missing`. Each endpoint has an option of its own (`--pub`, `--router`, `--network`, `--journal`,
`--registry`), for running it on other ports; `--registry ''` leaves the registry, and `map_server`, out.

```bash
python3 gui/mock_publisher.py
python3 gui/goz.py
```

## Web page

The manager serves Göz's views to a browser: open `http://MACHINE:6672/` from any machine that reaches it, where
MACHINE is the manager's machine's name or address. Nothing needs to be installed on the machine with the
browser.

- **Views:**
  - the table of services with Start, Stop and Restart, and a filter by name;
  - a service's tiles and graphs over the last 1, 5 or 15 minutes;
  - Usage: every service's CPU, memory, GPU and VRAM in large graphs, a line each, as Göz's Resource usage window
    shows them. Tick the services to compare, or use All and None; a double-click on a name shows that one alone.
    A service's **Pop out** opens it in a tab of its own;
  - logs, the network manager, the service registry's dialog and recording logs;
  - the Viewer, which merges the logs of several services and filters them (see [The Viewer](#the-viewer));
  - Activity, which lists everything done through the page.
- **A name, not a password.** The page asks who you are, and records the name with every action, in Activity and
  in the manager's log ("Action by NAME from ADDRESS: ..."). The name is not checked. Whoever reaches the port can
  see the services and their logs, start, stop and restart them, and record logs. Registering, changing or
  removing a service from another machine works only with `RemoteRegistration: true`.
- **Recording logs** writes the chosen journals into `Records` on the manager's machine, a folder per recording,
  until it is stopped or reaches 1 GiB. The page lists the recordings and downloads their files; nothing is
  deleted through it.
- **How it runs:** the manager runs its own binary again as `tepegoz web`, as the account `nobody` when the
  manager runs as root, and starts it again when it fails. A fault in the page stops only the page. It stops
  with the manager. Its lines go to the manager's output, so under systemd to the manager's journal.
- **Moving it or turning it off:** the `Web` keys of [`Tepegoz`](#tepegoz). `tepegoz web` can also be run by hand,
  by default on 127.0.0.1 only: see `tepegoz --help`.
- **Plain HTTP,** so any browser opens it, with no certificate to install. It is meant for closed networks: names
  and everything the page shows cross the network unencrypted.
- **Through a port forward or an SSH tunnel** it opens on whichever port the browser uses, such as
  `ssh -L 16672:localhost:6672 MACHINE` and then `http://localhost:16672/`. It answers only to the machine's own
  names (see `Hosts` under [`Tepegoz`](#tepegoz)), and takes commands only from the page itself, not from a page of
  another site or of another port.

### The Viewer

The Viewer tab reads the journals of every service and of the manager, merged into one list by the time the
journal gave each line, and narrows them with panels, rules and a search. It reads once a second, up to 10,000 lines
at a time, and again at once when there were more, so it catches up with a busy service without losing lines. It
starts with the newest 10,000 lines.

- **Reading a line:** a line of the form `[LEVEL] Source [Tag][Tag] key=value (Name) ...` is read into its level,
  source, tags (a path, `ZMQ > PubIntercept > TX`), key=value pairs, the name in brackets after a value, and its
  message, the rest after the tags. A line of another form is kept as it is, without a level, unless the journal
  gave it a priority of notice or worse. Another form can be read with a regular expression of your own, under
  **Settings**.
- **What it reads:** **Services...** picks the journals; by default every service and the manager (`tepegoz` in
  the list). A change empties the list and reads again. **Pause** stops reading, **Resume** goes on where it
  stopped.
- **The list** follows the newest line while it is scrolled to the end; scrolled up, it stays where it is, and
  **Back to the end** returns. It keeps at most 500,000 lines (**Settings**), the oldest leaving first, and draws
  only the rows in sight. A click shows a line's fields under the list; the arrow keys, Page Up/Down, Home and
  End move through it. WARN lines are yellow, ERROR red.
- **Panels:** Services, Levels, Sources and Tags list what the lines hold, with a count each. Untick one to hide its
  lines; something seen for the first time is shown. Hiding a tag hides the tags under it.
- **Rules:** a field (line, message, service, source, tag, a key, a key's name, level), a comparison (`=`, `!=`,
  contains, not contains, regex, `>`, `>=`, `<`, `<=`), a value and an action. **Hide** always wins; with a
  **Show** rule, a line must match at least one; **Highlight** only colours. `>` and `<` compare numbers as numbers
  (`0x10` included) and levels by severity. Rules can be switched off or removed.
- **Search:** text without regard to case, or `/a regular expression/`. **Filter** hides what it does not find;
  **Find** only marks it, and Enter goes to the next line found, Shift+Enter to the one before.
- **WARN and above always shown** (on by default, the level can be changed): such lines ignore the panels, Show
  rules and the search; only a Hide rule hides them. A line is shown when
  `(its level is exempt OR (it passes the panels AND a Show rule, if any, AND the search)) AND no Hide rule matches`.
- **Right-click a line** to hide its source or service, show only its source, hide one of its tags, make a Hide,
  Show or Highlight rule from one of its keys or key names (`type = KeepAliveCommand`), **follow this corr** (a
  Show rule for its `corr`, so a command and its answers show together; off without a `corr` or with 0), open it
  in the event view, or copy the line or its message. A rule that is there already is not added again.
- **Event view:** "when X came, what happened around it?". A query (a field, a comparison, a value) lists the
  matching lines on the left; on the right are all lines within ±T ms (1000 by default) or ±N lines of the chosen
  one, with each line's distance from it in ms. ▲ and ▼ go through the matches. **All matches** puts the
  surroundings of every match in one list, overlapping ones joined. The surroundings are not filtered unless
  **Apply the main filters** is ticked. A double click shows the line in the main list.
- **Profiles:** the panels, rules, search, the exemption and the event view's query, saved under a name in this
  browser. `*` after the name means changes not yet saved. The last one used comes back when the page opens.
  **Export** saves a profile to a file (JSON, which can be edited by hand) and **Import** loads one.
- **Open file...** reads a text file into the list instead of the journals: a recording from the Recording view
  (`journalctl -o short-iso` lines, with or without fractions of a second), lines that begin with `HH:MM:SS.mmm`,
  or any text. **Back to live** reads the journals again.
- **A slow journal:** the manager's journal server gives journalctl 5 s. Where 10,000 lines take longer, on a slow
  machine or with a large journal, the Viewer reads fewer at a time and the status line says so; it still reads
  every line.
- **Lines journald drops:** journald keeps at most 10,000 lines in 30 s from one unit (more when the disk has much
  free space), and every service runs inside `tepegoz.service`, so they share that limit. Lines beyond it are
  dropped before anything can read them, and journald logs how many it suppressed. To raise it on a machine:

  ```bash
  sudo mkdir -p /etc/systemd/system/tepegoz.service.d
  printf '[Service]\nLogRateLimitIntervalSec=30s\nLogRateLimitBurst=100000\n' |
      sudo tee /etc/systemd/system/tepegoz.service.d/log-rate.conf
  sudo systemctl daemon-reload
  sudo systemctl restart tepegoz
  ```

## Ports and network access

| Port | Direction | Used by | Content |
|---|---|---|---|
| 5557 | Clients connect to the manager | Services (heartbeats), the command line, the GUI, the web page's gateway | Message broker (ZeroMQ ROUTER) |
| 6667 | Clients subscribe | GUI, `status`, `tpz_watch` | Detailed health reports, every 500 ms and at once when a service's state changes |
| 6669 | Clients subscribe | GUI | Broker status every second, and broker events (JSON) |
| 6670 | Clients connect to the manager | GUI | Journal server |
| 6671 | Clients connect to the manager | The command line, the GUI, `tpz_request` | Service registry: registers, changes and removes services. 127.0.0.1 only, unless `RemoteRegistration: true` |
| 6672 | Browsers connect to the page | Any browser | The [web page](#web-page) (HTTP), served by the manager's child `tepegoz web`. Every interface unless `Web: Listen` says otherwise |

The manager listens on every interface, except on 6671, which listens on 127.0.0.1 unless `RemoteRegistration:
true`. There is no authentication: anyone who can reach these ports can read the logs and send commands, and
anyone who can reach 6671 can make the manager run any program as root. Keep them behind a firewall that admits
only the machines that run the GUI or a browser.

The ports are fixed in the code, so two managers cannot run on one machine. Stop the installed service before
starting another manager by hand.

## Testing with TestServices

`manager/TestServices/` holds programs with planned behaviours and configurations that run them. Examples:
- a program that exits with a given code;
- one that crashes by a given signal;
- one that ignores SIGTERM;
- one that sends heartbeats and then stops;
- one that starts children or escapes its process group;
- one that floods its output.

`run_scenarios.py` runs the manager with each configuration and checks what it does. See
[TestServices/README.md](../manager/TestServices/README.md).

```bash
python3 manager/TestServices/scripts/run_scenarios.py --build-dir build
python3 /usr/share/tepegoz/test-setup/run_scenarios.py --prefix /usr
```

The `everything` configuration runs one program of each kind, which makes a lively manager to watch in the GUI.
