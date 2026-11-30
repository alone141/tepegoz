# Göz in the browser: what the trial left open

The trial of 2026-11-30 is described in [GOZ_WEB_DESIGN.md](../GOZ_WEB_DESIGN.md), "What the trial showed". Its
code is in the tree: `manager/WebGateway/` and `manager/third_party/cpp-httplib/`. This folder keeps one
program for the one question the trial could not answer on this machine.

## A request that gets no answer

**What was seen,** in WSL1 (Ubuntu 20.04 on the Windows kernel, which stands in for Linux sockets with its own):
now and then a request to a cpp-httplib server gets no answer. The server finds nothing to read on the new
connection for the 5 s it waits and closes it, and the client reports "Failed to read connection" after 5.0 s.

| Where | How often |
|---|---|
| The library alone, with `stall_probe.cpp`: a new server and one request each round | 2 of 4,000 rounds |
| The gateway's 28 tests, run 80 times over | 2 runs had one such request |
| Two of those tests run 300 times, then four others 300 times | 1 run and 3 runs had one |
| All 625 tests of the tree at once, with `ctest -j8` | 1 request, so 1 test failed |

**What is known:** the gateway's code and ZeroMQ are not the cause, since the library alone shows it.

**What is not known:** whether WSL1 or the library is. Everything here ran in WSL1; nothing ran on a real Linux
kernel. A further probe with plain sockets was built, but the file could not be read or run afterwards on this
machine, so it gave no answer.

**How to find out,** on a machine with a real Linux kernel and GCC 10, from the repository's folder:

```text
g++-10 -std=c++20 -O2 -isystem manager/third_party/cpp-httplib docs/goz-web-trial/stall_probe.cpp -pthread -o stall_probe
./stall_probe 20000
```

It takes about two minutes and ends with a line such as `20000 rounds: 0 without an answer, 0 slower than 1 s`.

- **0 without an answer:** WSL1 was the cause, and the gateway's tests will be steady on the targets. In WSL1 one
  of them will keep failing now and then, each time with "Failed to read connection" after 5 s.
- **Any other number:** the library has the fault on Linux too. Step 1 should not build on it before that is
  understood; CivetWeb is the second choice in the design note.
