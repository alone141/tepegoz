# Göz in the browser: a request that gets no answer in WSL

The trial of 2026-11-30 and step 1 are described in [GOZ_WEB_DESIGN.md](../GOZ_WEB_DESIGN.md). Their code is in
the tree: `manager/WebGateway/` and `manager/third_party/cpp-httplib/`. This folder keeps the two programs that
were used to find where the fault below lies.

## What was seen

In WSL1 (Ubuntu 20.04 on the Windows kernel, which stands in for Linux sockets with its own), now and then a
request to the gateway gets no answer. The server finds nothing to read on the new connection for the 5 s it
waits, and closes it; the client reports "Failed to read connection" after 5.0 s. The gateway's tests then fail
now and then, always this way.

| Where | How often |
|---|---|
| cpp-httplib alone, with `stall_probe.cpp`: a new server and one request each round | 2 of 4,000 rounds |
| The trial's 28 tests, run 80 times over | 2 runs had one such request |
| All 625 tests of the tree at once, with `ctest -j8` | 1 request, so 1 test failed |
| Step 1's 44 tests, run 30 times, then 60 times | 4 failed in the first run, 11 in the second |
| **Plain sockets in Python, with `poll_check.py`:** a request sent, then accepted and polled in 10 ms steps | 2 of 3,000 never seen within 6 s; 6 of 3,000 when another connection on the listener had just closed |

## Where the fault lies

**In WSL1, not in the library or the gateway.** The last row involves no HTTP library, no C++ and no
gateway: Python's own sockets lose the request the same way. On those rounds `poll` never reports the data that
was sent, for 6 s. That is WSL1's socket layer, or Windows software that handles its sockets underneath. The
security software is a candidate: it also stopped a C++ build of the same check twice, replacing the program with
a file of 528 bytes.

**What is still not done:** a run on a real Linux kernel, to see the count fall to 0 there. Both programs here
are for that.

## How to check on a real kernel

From the repository's folder, on a machine with a real Linux kernel:

```text
python3 docs/goz-web-trial/poll_check.py 3000
g++-10 -std=c++20 -O2 -isystem manager/third_party/cpp-httplib docs/goz-web-trial/stall_probe.cpp -pthread -o stall_probe
./stall_probe 20000
```

Each takes a few minutes. Both should end with no request left unseen: `0 never seen within 6 s` and
`0 without an answer`. Then the gateway's tests are steady on the targets. In WSL1 one of them will keep failing
now and then, each time with "Failed to read connection" after 5 s.
