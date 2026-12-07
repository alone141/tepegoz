#!/usr/bin/env python3
"""
A stand-in Tepegöz manager for testing the GUI.

PUB  (bind)  – broadcasts array of DetailedHealthReport, GPU use included
               (--no-gpu: as a manager on a machine without the NVIDIA driver)
ROUTER (bind) – accepts DEALER commands with:
      identity = b"GUI" (or the CLI's b"PMC", or the web page's b"WEB")
      frame0   = b"BPM"
      frame1   = packed CommandMessage (65 B)
    and answers the GUI and WEB identities with [b"BPM"][b"1" | b"0"], as the manager does.
PUB  (bind, --network) – the network manager's status and events (network_status):
      BPM is connected; running processes connect and send heartbeats, unhealthy
      ones go quiet, stopped ones leave; the GUI joins with its first command.
      --missing NAME keeps a heartbeating process off the network manager.
ROUTER (bind, --journal) – the manager's journal server (remote_journal): the
      manager and every running process write journal lines now and then, and
      the GUI reads them as from a manager on another machine. Each running
      process has a cgroup holding its pid, and a worker child for the GPU users.
      Beside those lines the services and the manager (pm) write --log-rate lines
      a second in logviewer's format ("[INFO ] Source [Tag][Tag] key=value …"):
      requests in one service and their answers in another share a corr, with
      some WARN and ERROR, and some lines without the format. The journal keeps
      the last 200,000 entries and starts with --log-history of them. It answers
      the web page's "services" reads (several services and pm in one read, up
      to 10,000 lines, the oldest ones after a cursor) as the journal server does.
ROUTER (bind, --registry) – the manager's service registry (service_registry):
      version, list, show, add, replace, update and remove, from services kept in
      memory. The six processes are the main file's; map_server is registered,
      and path_planner depends on it. A registered service joins the reports and
      starts; a changed running one is marked "restart to apply" until it
      restarts; a removed one leaves. The checks are a stand-in for the manager's:
      every absolute path exists except one whose file name starts with "missing".
"""

from __future__ import annotations

import argparse
import copy
import ctypes
import heapq
import json
import random
import re
import signal
import sys
import time
import uuid
from typing import Any, Dict, List, Optional, Tuple

import zmq

from network_status import STATUS_VERSION, format_age_ms

from health_structs import (
    COMMAND_SIZE,
    GUI_IDENTITY,
    WEB_IDENTITY,
    CommandEnum,
    CommandMessage,
    DetailedHealthReport,
    GpuState,
    REPORT_SIZE,
    RuntimeState,
    make_command_message,   # only for size check
)


PROCESSES = [
    "sensor_fusion",
    "path_planner",
    "vision_pipeline",
    "control_loop",
    "telemetry_bridge",
    "logger_daemon",
]
# The processes that use a GPU: (VRAM, utilization range in percent).
GPU_USERS = {
    "vision_pipeline": (2_100 * 1024 * 1024, (35, 90)),
    "sensor_fusion":   (600 * 1024 * 1024, (5, 30)),
}


def make_report(
    name: str,
    pid: int,
    state: RuntimeState,
    mem: int,
    cpu_usec: int,
    start_ns: int,
    last_seen_ns: int,
    missed: int,
    restarts: int,
    snap_ns: int,
    gpu_state: GpuState = GpuState.SAMPLED,
    gpu_util: int = 0,
    vram: int = 0,
    restart_to_apply: bool = False,
) -> DetailedHealthReport:
    r = DetailedHealthReport()
    name_bytes = name.encode("utf-8")[:63]
    r.processName = name_bytes + b"\x00" * (64 - len(name_bytes))
    r.pid = pid
    r.memoryUsageInBytes = mem
    r.cpuUsageInUsec = cpu_usec
    r.runtimeHealth.state = int(state)
    r.runtimeHealth.restartToApply = 1 if restart_to_apply else 0
    r.runtimeHealth.start_time = start_ns
    r.runtimeHealth.lastSeen = last_seen_ns
    r.runtimeHealth.missedBeats = missed
    r.runtimeHealth.restartCount = restarts
    r.snapshotTime = snap_ns
    r.gpuUsage.state = int(gpu_state)
    r.gpuUsage.utilizationPercent = gpu_util
    r.gpuUsage.memoryUsageInBytes = vram
    return r


def reports_to_bytes(reports: List[DetailedHealthReport]) -> bytes:
    size = len(reports) * REPORT_SIZE
    buf = (ctypes.c_char * size)()
    for i, rep in enumerate(reports):
        ctypes.memmove(
            ctypes.addressof(buf) + i * REPORT_SIZE,
            ctypes.addressof(rep),
            REPORT_SIZE,
        )
    return bytes(buf)


class MockNetwork:
    """The network manager's side: who is connected, and the status and events it publishes."""

    def __init__(self, sock: zmq.Socket, endpoint: str) -> None:
        self.sock = sock
        self.endpoint = endpoint
        self.started_ms = int(time.time() * 1000)
        self.dealers: Dict[str, dict] = {}
        self.next_port = 40000
        self.forwarded = 0
        self.not_delivered = 0
        self.last_status_ms = 0
        self.join("BPM")

    def join(self, name: str) -> None:
        now = int(time.time() * 1000)
        address = f"127.0.0.1:{self.next_port}"
        self.next_port += 1
        self.dealers[name] = {"address": address, "since": now, "messages": 1, "lastMessage": now}
        self.event("info", "joined", name, f"joined from {address}")

    def leave(self, name: str) -> None:
        dealer = self.dealers.pop(name)
        age = format_age_ms(int(time.time() * 1000) - dealer["since"]).replace(" ", "")
        self.event("info", "left", name,
                   f"left {dealer['address']} after {age}, {dealer['messages']} messages")

    def sent(self, name: str) -> None:
        dealer = self.dealers[name]
        dealer["messages"] += 1
        dealer["lastMessage"] = int(time.time() * 1000)
        self.forwarded += 1

    def event(self, level: str, kind: str, name: str, text: str) -> None:
        self.publish(b"event", {"version": STATUS_VERSION, "time": int(time.time() * 1000),
                                "level": level, "kind": kind, "name": name, "text": text})

    def publish_status_if_due(self) -> None:
        now = int(time.time() * 1000)
        if now - self.last_status_ms < 1000:
            return
        self.last_status_ms = now
        self.publish(b"status", {
            "version": STATUS_VERSION, "endpoint": self.endpoint, "started": self.started_ms, "now": now,
            "totals": {"forwarded": self.forwarded, "notDelivered": self.not_delivered, "rejected": 0},
            "dealers": [{"name": name, **d} for name, d in sorted(self.dealers.items())],
            "unnamed": [],
        })

    def publish(self, topic: bytes, payload: dict) -> None:
        self.sock.send_multipart([topic, json.dumps(payload).encode()])


# The journal server's limits (JournalServer.hpp).
JOURNAL_DEFAULT_LINES = 50
JOURNAL_MAX_LINES = 1000
JOURNAL_MAX_SERVICES_LINES = 10000
JOURNAL_MAX_SERVICES = 256
JOURNAL_MAX_NAME_BYTES = 63
JOURNAL_MAX_CURSOR = 512
# The cgroup that holds task_pm and every task_<name>, as journald writes it in _SYSTEMD_CGROUP.
CGROUP_PARENT = "/system.slice/tepegoz.service"
DEFAULT_LOG_RATE = 50.0
DEFAULT_LOG_HISTORY = 200_000

# syslog's priority of each level of logviewer's format; a line a service prints on stdout is 6 whatever its level.
LEVEL_PRIORITY = {"DEBUG": 7, "INFO": 6, "WARN": 4, "ERROR": 3}
# Request/answer exchanges between two services: (path tag, request type and name, answer type and name, the
# requester's source, the handler's source).
EXCHANGES = [
    ("Plan", 21, "PlanRequest", 22, "PlanReply", "PlanRequestSender", "PlanRequestHandler"),
    ("Tracks", 31, "TrackQuery", 32, "TrackReport", "TrackQueryClient", "TrackQueryServer"),
    ("Camera", 41, "FrameGrab", 42, "FrameReady", "FrameGrabCommander", "FrameGrabWorker"),
    ("Telemetry", 51, "TelemetryPush", 52, "TelemetryAck", "TelemetryUplink", "TelemetryCollector"),
    ("Map", 61, "TileFetch", 62, "TileData", "TileFetchClient", "TileServer"),
]
# How an answer fails now and then: (level, status).
FAILURES = [("WARN", "2 (Partial)"), ("ERROR", "5 (Timeout)"), ("ERROR", "7 (Rejected)")]
STATES = ["1 (Running)", "1 (Running)", "1 (Running)", "4 (Unhealthy)"]
# Lines without the format, as libraries and runtimes print them: (priority, text).
PLAIN_LINES = [
    (6, "Connected to broker at tcp://127.0.0.1:5557"),
    (6, "starting worker thread {n}"),
    (6, "frame {n} decoded in {ms} ms"),
    (6, "GC: collected {n} objects in {ms} ms"),
    (4, "warning: clock skew of {ms} ms against the time server"),
    (3, "Traceback (most recent call last): ValueError: frame {n} has no header"),
    (6, "    at com.example.pipeline.Stage.run(Stage.java:{n})"),
]


def log_line(level: str, source: str, tags: List[str], pairs: List[Tuple[str, Any]], text: str = "") -> str:
    """A line in logviewer's format: "[INFO ] Source [Tag][Tag] key=value key=value (Name) free text"."""
    parts = [f"[{level:<5}]", source]
    if tags:
        parts.append("".join(f"[{tag}]" for tag in tags))
    parts += [f"{key}={value}" for key, value in pairs]
    if text:
        parts.append(text)
    return " ".join(parts)


class LogTraffic:
    """What the services and the manager write to the journal, in logviewer's format, at a given rate.

    Exchanges tie a request in one service to the lines that answer it in another by corr, at later times; between
    them come broadcasts (corr=0), metrics, warnings, errors, and lines without the format.
    """

    def __init__(self, rng: random.Random, manager_ident: str):
        self.rng = rng
        self.manager_ident = manager_ident
        self.rate = 0.0
        self.started_us = 0
        self.scheduled = 0  # lines scheduled since started_us
        self.pending: List[tuple] = []  # heap of (time µs, order, ident, pid, priority, message)
        self.order = 0
        self.corr = rng.randint(1000, 5000)
        self.seq = 0  # a counter some lines show

    def restart(self, rate: float, now_us: int) -> None:
        self.rate = rate
        self.started_us = now_us
        self.scheduled = 0

    def due(self, now_us: int, pids: Dict[str, int], manager_pid: int) -> List[tuple]:
        """Schedule lines at the rate up to now; return those whose time has come, oldest first."""
        if self.rate > 0:
            if self.rate * (now_us - self.started_us) / 1e6 - self.scheduled > self.rate * 10:
                # A pause of the mock: go on from now rather than make up for it at once.
                self.started_us = now_us - int(self.scheduled / self.rate * 1e6)
            while self.scheduled < self.rate * (now_us - self.started_us) / 1e6:
                start = self.started_us + int(self.scheduled / self.rate * 1e6)
                self.scheduled += self._start(start, pids, manager_pid)
        lines = []
        while self.pending and self.pending[0][0] <= now_us:
            lines.append(heapq.heappop(self.pending))
        return lines

    def _push(self, time_us: int, ident: str, pid: int, priority: int, message: str) -> None:
        self.order += 1
        heapq.heappush(self.pending, (time_us, self.order, ident, pid, priority, message))

    def _start(self, t: int, pids: Dict[str, int], manager_pid: int) -> int:
        """Schedule what starts at t: an exchange or a single line. Returns how many lines."""
        rng = self.rng
        names = sorted(pids)
        roll = rng.random()
        if roll < 0.07 or not names:
            self._manager_line(t, pids, manager_pid)
            return 1
        if roll < 0.50 and len(names) >= 2:
            return self._exchange(t, pids, names)
        name = rng.choice(names)
        pid = pids[name]
        self.seq += 1
        if 0.50 <= roll < 0.58:
            self._push(t, name, pid, 6, log_line(
                "INFO", "InterceptListSenderProcessor", ["ZMQ", "PubIntercept", "TX"],
                [("type", "11 (InterceptList)"), ("corr", 0), ("count", rng.randint(0, 40))]))
        elif roll < 0.75:
            self._push(t, name, pid, 6, log_line(
                "DEBUG", "HeartbeatSender", ["ZMQ", "Heartbeat", "TX"], [("seq", self.seq), ("period_ms", 500)]))
        elif roll < 0.83:
            self._push(t, name, pid, 6, log_line(
                "DEBUG", "MetricsReporter", ["Metrics"],
                [("cpu", f"{rng.uniform(0, 90):.1f}"), ("rss_mb", rng.randint(40, 900)),
                 ("queue", rng.randint(0, 64))]))
        elif roll < 0.88:
            self._push(t, name, pid, 6, log_line(
                "WARN", "QueueMonitor", ["ZMQ", "Queue"], [("depth", rng.randint(700, 1000)), ("limit", 1000)],
                "slow consumer"))
        elif roll < 0.90:
            self._push(t, name, pid, 6, log_line(
                "ERROR", "CacheWriter", ["IO", "Disk"],
                [("path", f"/var/lib/{name}/cache"), ("errno", "28 (ENOSPC)")], "write failed"))
        else:
            priority, text = rng.choice(PLAIN_LINES)
            self._push(t, name, pid, priority, text.format(n=rng.randint(1, 99999), ms=rng.randint(1, 900)))
        return 1

    def _exchange(self, t: int, pids: Dict[str, int], names: List[str]) -> int:
        """A request from one service, handled by another: the same corr on every line, each later than the last."""
        rng = self.rng
        asker, handler = rng.sample(names, 2)
        tag, request_type, request_name, answer_type, answer_name, sender_source, handler_source = rng.choice(EXCHANGES)
        self.corr += 1
        request = f"{request_type} ({request_name})"
        answer = f"{answer_type} ({answer_name})"
        sent = t
        self._push(t, asker, pids[asker], 6, log_line(
            "INFO", sender_source, ["ZMQ", tag, "TX"], [("type", request), ("corr", self.corr), ("to", handler)]))
        t += rng.randint(300, 3000)
        self._push(t, handler, pids[handler], 6, log_line(
            "INFO", handler_source, ["ZMQ", tag, "RX"], [("type", request), ("corr", self.corr), ("from", asker)]))
        lines = 2
        if rng.random() < 0.5:
            t += rng.randint(1000, 20000)
            self._push(t, handler, pids[handler], 6, log_line(
                "DEBUG", handler_source, [tag, "Work"],
                [("corr", self.corr), ("items", rng.randint(1, 500)), ("took_ms", rng.randint(1, 40))]))
            lines += 1
        failed = rng.random() < 0.08
        level, status = rng.choice(FAILURES) if failed else ("INFO", "0 (Ok)")
        t += rng.randint(500, 30000)
        self._push(t, handler, pids[handler], 6, log_line(
            level, handler_source, ["ZMQ", tag, "TX"], [("type", answer), ("corr", self.corr), ("status", status)]))
        t += rng.randint(300, 3000)
        self._push(t, asker, pids[asker], 6, log_line(
            level, sender_source, ["ZMQ", tag, "RX"],
            [("type", answer), ("corr", self.corr), ("status", status), ("rtt_ms", (t - sent) // 1000)],
            "giving up after 3 tries" if failed and level == "ERROR" else ""))
        return lines + 2

    def _manager_line(self, t: int, pids: Dict[str, int], manager_pid: int) -> None:
        """The manager's own line, with the priority of its level, as its logger writes to the journal."""
        rng = self.rng
        if pids and rng.random() < 0.7:
            name = rng.choice(sorted(pids))
            state = rng.choice(STATES)
            level = "WARN" if state.startswith("4") else "DEBUG"
            missed = 2 if level == "WARN" else 0
            message = log_line(level, "Supervisor", ["Process", "Health"],
                               [("name", name), ("pid", pids[name]), ("state", state), ("missed", missed)])
        elif rng.random() < 0.5:
            level = "INFO"
            message = log_line(level, "Broker", ["ZMQ", "Route"],
                               [("from", "GUI"), ("to", "BPM"), ("type", "3 (Command)"), ("corr", 0)])
        else:
            level = "INFO"
            message = f"Reloaded the configuration: 0 added, 0 removed, {len(pids)} kept"
        self._push(t, self.manager_ident, manager_pid, LEVEL_PRIORITY[level], message)


def is_service_name(name: str) -> bool:
    """A name the journal server takes: 1 to 63 bytes, not . or .., without '/' or control characters."""
    if not name or len(name.encode("utf-8")) > JOURNAL_MAX_NAME_BYTES or name in (".", ".."):
        return False
    return all(ord(c) >= 0x20 and c not in "\x7f/" for c in name)


def is_cursor(cursor: str) -> bool:
    return len(cursor) <= JOURNAL_MAX_CURSOR and all(0x20 < ord(c) < 0x7f for c in cursor)


class MockJournal:
    """The manager's journal server: answers version, journal, unit-status and members like JournalServer.

    The journal is a ring of RING entries, oldest first: what the main loop writes, and the traffic of LogTraffic.
    """

    MANAGER_IDENT = "tepegoz"
    RING = 200_000

    def __init__(self, sock: zmq.Socket, manager_pid: int, log_rate: float = 0.0):
        self.sock = sock
        self.manager_pid = manager_pid
        self.log_rate = log_rate
        # (time µs, ident, pid, priority, message), oldest first; entry i has the sequence number first_seq + i.
        self.entries: List[tuple] = []
        self.first_seq = 1
        self.last_us = 0
        self.seqnum_id = uuid.uuid4().hex
        self.boot_id = uuid.uuid4().hex
        self.boot_us = time.time_ns() // 1000 - 3_600_000_000 * 5
        self.traffic = LogTraffic(random.Random(), self.MANAGER_IDENT)
        # name -> pid of the running services, which write the traffic; set by the main loop
        self.pids: Dict[str, int] = {}
        # name -> [(pid, rss bytes, comm, cmdline)]: the cgroups of the running processes, set by the main loop
        self.cgroups: Dict[str, List[tuple]] = {}

    def write(self, ident: str, pid: int, message: str, priority: int = 6) -> None:
        self._append(time.time_ns() // 1000, ident, pid, priority, message)

    def _append(self, time_us: int, ident: str, pid: int, priority: int, message: str) -> None:
        # Each entry is later than the one before, as the journal shows them in time order.
        self.last_us = max(time_us, self.last_us + 1)
        self.entries.append((self.last_us, ident, pid, priority, message))
        excess = len(self.entries) - self.RING
        if excess > self.RING // 10:
            del self.entries[:excess]
            self.first_seq += excess

    def fill_history(self, count: int) -> None:
        """Write about count entries of traffic before now, at the log rate (or the default one without it)."""
        count = min(count, self.RING)
        pace = self.log_rate if self.log_rate > 0 else DEFAULT_LOG_RATE
        now = time.time_ns() // 1000
        if count > 0:
            t = now - int(count / pace * 1e6)
            self.boot_us = min(self.boot_us, t - 3_600_000_000)  # the machine was up before the history began
            self.traffic.restart(pace, t)
            while t < now:
                t = min(t + 1_000_000, now)
                self._take(self.traffic.due(t, self.pids, self.manager_pid))
        self.traffic.restart(self.log_rate, now)

    def generate(self) -> None:
        """Write the traffic whose time has come."""
        self._take(self.traffic.due(time.time_ns() // 1000, self.pids, self.manager_pid))

    def _take(self, lines: List[tuple]) -> None:
        for time_us, _order, ident, pid, priority, message in lines:
            self._append(time_us, ident, pid, priority, message)

    def answer(self) -> None:
        frames = self.sock.recv_multipart(zmq.NOBLOCK)
        # [identity][empty][request…] from a REQ client, [identity][request…] from a DEALER.
        envelope = frames[:2] if len(frames) > 1 and frames[1] == b"" else frames[:1]
        request = [f.decode("utf-8", errors="replace") for f in frames[len(envelope):]]
        status, payload = self._handle(request)
        self.sock.send_multipart(envelope + [status, payload.encode("utf-8")])

    def _handle(self, request: List[str]):
        name = request[0] if request else ""
        if name == "version":
            return b"ok", "3"
        if name == "members":
            lines = []
            for cgroup in sorted(self.cgroups):
                lines.append(f"cgroup\t{cgroup}")
                lines += [f"pid\t{cgroup}\t{pid}\t{rss}\t{comm}\t{cmdline}"
                          for pid, rss, comm, cmdline in self.cgroups[cgroup]]
            return b"ok", "".join(line + "\n" for line in lines)
        if name == "unit-status":
            return b"ok", (
                "● tepegoz.service - Tepegoz (mock)\n"
                "     Loaded: loaded (/etc/systemd/system/tepegoz.service; enabled)\n"
                "     Active: active (running)\n"
                f"   Main PID: {self.manager_pid} (tepegoz)\n"
            )
        if name != "journal" or len(request) < 2:
            return b"error", "unknown request; the journal server answers version, journal, unit-status and members"
        kind = request[1]
        value = request[2] if len(request) > 2 else ""
        lines_text = request[3] if len(request) > 3 else ""
        lines = int(lines_text) if lines_text.isdigit() else JOURNAL_DEFAULT_LINES
        after = request[4] if len(request) > 4 else ""
        if kind == "services":
            # The real one runs a single journalctl with one _SYSTEMD_CGROUP match per name.
            names = value.split(",")
            for number, service in enumerate(names):
                if not service:
                    return b"error", ("empty service name; list the services as NAME,NAME,... with one comma "
                                      "between two names")
                if not is_service_name(service):
                    return b"error", "bad service name"
                if number == JOURNAL_MAX_SERVICES:
                    return b"error", f"too many services; one read lists at most {JOURNAL_MAX_SERVICES}"
            if lines_text and (not lines_text.isdigit() or len(lines_text) > 9):
                return b"error", "bad line count"
            # pm is the manager's own cgroup, task_pm.
            field, wanted = 1, {self.MANAGER_IDENT if service == "pm" else service for service in names}
            lines = min(max(lines, 1), JOURNAL_MAX_SERVICES_LINES)
        elif kind in ("manager", "service"):
            field, wanted = 1, {self.MANAGER_IDENT if kind == "manager" else value}
        elif kind == "pid":
            field, wanted = 2, {int(value)} if value.isdigit() else set()
        else:
            return b"error", "unknown journal target; use manager, service, pid or services"
        if kind != "services":
            lines = min(max(lines, 1), JOURNAL_MAX_LINES)
        if not is_cursor(after):
            return b"error", "bad journal cursor"
        chosen: List[int] = []
        if after:
            # journalctl -n N --after-cursor: the oldest N entries after the cursor, so a reader that is behind
            # catches up.
            start = self._index_after(after)
            if start is None:
                return b"error", "bad journal cursor"
            for index in range(start, len(self.entries)):
                if self.entries[index][field] in wanted:
                    chosen.append(index)
                    if len(chosen) == lines:
                        break
        else:
            # journalctl -n N: the newest N, in time order.
            for index in range(len(self.entries) - 1, -1, -1):
                if self.entries[index][field] in wanted:
                    chosen.append(index)
                    if len(chosen) == lines:
                        break
            chosen.reverse()
        return b"ok", "".join(json.dumps(self._record(index, kind == "services")) + "\n" for index in chosen)

    def _index_after(self, cursor: str) -> Optional[int]:
        """Where the entries after a cursor start; None for a cursor that is not one."""
        fields = dict(part.split("=", 1) for part in cursor.split(";") if "=" in part)
        try:
            if fields.get("s") == self.seqnum_id or "t" not in fields:
                return max(int(fields["i"], 16) - self.first_seq + 1, 0)
            after_us = int(fields["t"], 16)
        except (KeyError, ValueError):
            return None
        # A cursor of another journal, such as an earlier run of the mock: the entries written after its time.
        for index, entry in enumerate(self.entries):
            if entry[0] > after_us:
                return index
        return len(self.entries)

    def _record(self, index: int, services: bool) -> dict:
        """The entry as journalctl -o json writes it; for a services read only the fields it asks for."""
        time_us, ident, pid, priority, message = self.entries[index]
        seq = self.first_seq + index
        record = {
            "__CURSOR": (f"s={self.seqnum_id};i={seq:x};b={self.boot_id};m={time_us - self.boot_us:x};t={time_us:x};"
                         f"x={(seq * 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF:016x}"),
            "__REALTIME_TIMESTAMP": str(time_us),
            "__MONOTONIC_TIMESTAMP": str(time_us - self.boot_us),
            "_BOOT_ID": self.boot_id,
        }
        if not services:
            record["_HOSTNAME"] = "mock-target"
            record["SYSLOG_IDENTIFIER"] = ident
        record["PRIORITY"] = str(priority)
        record["_PID"] = str(pid)
        record["_SYSTEMD_CGROUP"] = f"{CGROUP_PARENT}/task_{'pm' if ident == self.MANAGER_IDENT else ident}"
        record["MESSAGE"] = message
        return record


class MockServices:
    """The simulated services, as the health reports show them. Services come and go through the registry."""

    def __init__(self, names: List[str]):
        self.names: List[str] = []  # in report order
        self.states: Dict[str, RuntimeState] = {}
        self.pids: Dict[str, int] = {}
        self.start_times: Dict[str, int] = {}
        self.cpu_base: Dict[str, int] = {}
        self.mem_base: Dict[str, int] = {}
        self.restarts: Dict[str, int] = {}
        self.missed: Dict[str, int] = {}
        self.manual: Dict[str, bool] = {}
        self.restart_to_apply: Dict[str, bool] = {}
        for i, name in enumerate(names):
            self.add(name, RuntimeState.RUNNING, pid=10000 + i)
            self.start_times[name] = time.time_ns() - random.randint(60, 3600) * 1_000_000_000
            self.restarts[name] = random.randint(0, 3)

    def add(self, name: str, state: RuntimeState, pid: int = 0, manual: bool = False) -> None:
        self.names.append(name)
        self.states[name] = state
        self.pids[name] = pid
        self.start_times[name] = time.time_ns() if pid else 0
        self.cpu_base[name] = random.randint(1_000_000, 50_000_000)
        self.mem_base[name] = random.randint(20, 400) * 1024 * 1024
        self.restarts[name] = 0
        self.missed[name] = 0
        self.manual[name] = manual
        self.restart_to_apply[name] = False

    def remove(self, name: str) -> None:
        self.names.remove(name)
        for table in (self.states, self.pids, self.start_times, self.cpu_base, self.mem_base, self.restarts,
                      self.missed, self.manual, self.restart_to_apply):
            table.pop(name, None)

    def running(self, name: str) -> bool:
        return name in self.states and self.states[name] in (
            RuntimeState.STARTING, RuntimeState.RUNNING, RuntimeState.UNHEALTHY)

    def restart(self, name: str) -> None:
        """A start or restart: the new definition, if one waits, takes effect."""
        self.states[name] = RuntimeState.STARTING
        self.manual[name] = False
        self.restart_to_apply[name] = False


# The registry's view of the files: the main file's services, and one per file in services.d.
MAIN_FILE = "/etc/tepegoz/tepegoz.yaml"
REGISTRY_FOLDER = "/etc/tepegoz/services.d"
RESERVED_NAMES = ("pm", "all", "BPM", "PMC", "GUI", "WEB")
TEXT_KEYS = ("ProcessName", "ExecutablePath", "Cwd", "StdioFilePath", "Display", "XAuthority")
INT_KEYS = {"MaxRestarts": (0, 1000), "RestartDelayMs": (0, None), "RestartResetMs": (0, None),
            "ForceKillTimeoutMs": (1000, None), "GracePeriodMs": (0, None), "HeartbeatPeriodMs": (1, None),
            "MissedHeartbeatThreshold": (1, 1000)}
FLOAT_KEYS = {"BackoffMultiplier": (1.0, 10.0)}
BOOL_KEYS = ("Enabled", "CheckHealth", "StdioAppend", "InheritParentEnvironment", "UseDisplay", "CreateProcessGroup",
             "InheritParentEnviroment")
CHOICE_KEYS = {"WorkMode": ("Auto", "Manual"), "RestartMode": ("Never", "OnFailure", "Always", "UnlessStopped"),
               "StdioMode": ("Inherit", "Pipe", "File", "NullDevice")}
LIST_KEYS = ("Args", "DependsOn", "EnvironmentVariables", "EnviromentVariables")
KNOWN_KEYS = set(TEXT_KEYS) | set(INT_KEYS) | set(FLOAT_KEYS) | set(BOOL_KEYS) | set(CHOICE_KEYS) | set(LIST_KEYS)
ALLOWED_PARAMETERS = {
    "version": (), "list": (), "show": ("name",),
    "add": ("name", "definition", "start", "dryRun"),
    "replace": ("name", "definition", "restart", "dryRun"),
    "update": ("name", "set", "unset", "restart", "dryRun"),
    "remove": ("name", "force", "dryRun"),
}
STATE_WORDS = {RuntimeState.UNKNOWN: "Unknown", RuntimeState.STARTING: "Starting", RuntimeState.RUNNING: "Running",
               RuntimeState.STOPPED: "Stopped", RuntimeState.UNHEALTHY: "Unhealthy"}


def mock_definitions(names: List[str]) -> Tuple[Dict[str, dict], Dict[str, dict]]:
    """(the main file's services, the registered ones) the mock registry starts with."""
    main_file = {
        name: {"ProcessName": name, "ExecutablePath": f"/opt/app/bin/{name}",
               "Args": ["--config", f"/etc/app/{name}.yaml"], "WorkMode": "Auto"}
        for name in names
    }
    registered = {
        "map_server": {"ProcessName": "map_server", "ExecutablePath": "/opt/maps/bin/map_server",
                       "Args": ["--port", "8090", "--tiles", "/var/lib/maps/tiles"], "Cwd": "/var/lib/maps",
                       "RestartMode": "Always", "EnvironmentVariables": {"MAP_CACHE": "/var/cache/maps"},
                       "UseDisplay": False},
    }
    if "path_planner" in main_file:
        main_file["path_planner"]["DependsOn"] = ["map_server"]
    return main_file, registered


def yaml_scalar(value: Any) -> str:
    if value is True or value is False:
        return "true" if value else "false"
    if value is None:
        return "null"
    if isinstance(value, (int, float)):
        return repr(value)
    text = str(value)
    plain = re.fullmatch(r"[A-Za-z_/][A-Za-z0-9_./=-]*( [A-Za-z0-9_./=-]+)*", text) is not None
    if plain and text.lower() not in ("true", "false", "null", "yes", "no", "on", "off"):
        return text
    return json.dumps(text)


def emit_yaml(definition: dict) -> str:
    """The file the registry would write: ProcessName first, then the keys in name order."""
    keys = [k for k in ("ProcessName",) if k in definition] + sorted(k for k in definition if k != "ProcessName")
    lines = []
    for key in keys:
        value = definition[key]
        if isinstance(value, dict):
            lines.append(f"{key}:")
            lines += [f"  {k}: {yaml_scalar(v)}" for k, v in value.items()]
        elif isinstance(value, list):
            lines.append(f"{key}: [{', '.join(yaml_scalar(v) for v in value)}]")
        else:
            lines.append(f"{key}: {yaml_scalar(value)}")
    return "".join(line + "\n" for line in lines)


def quoted(name: str) -> str:
    return f"'{name}'"


class MockRegistry:
    """The manager's service registry: answers [operation, parameters] with [status, JSON object] like the manager."""

    def __init__(self, sock: Optional[zmq.Socket], sim: MockServices, main_file: Dict[str, dict],
                 registered: Dict[str, dict], journal: Optional["MockJournal"] = None,
                 network: Optional["MockNetwork"] = None):
        self.sock = sock
        self.sim = sim
        self.journal = journal
        self.network = network
        # name -> (origin, definition): the main file's first, then services.d in file name order.
        self.services: Dict[str, Tuple[str, dict]] = {name: ("main", d) for name, d in main_file.items()}
        for name in sorted(registered):
            self.services[name] = ("registered", registered[name])

    # ── the socket ────────────────────────────────────────────────────────

    def answer(self) -> None:
        frames = self.sock.recv_multipart(zmq.NOBLOCK)
        envelope = frames[:2] if len(frames) > 1 and frames[1] == b"" else frames[:1]
        status, body = self.handle(frames[len(envelope):])
        self.sock.send_multipart(envelope + [status.encode(), json.dumps(body).encode()])

    def handle(self, frames: List[bytes]) -> Tuple[str, dict]:
        """The answer to one request's frames: (status, object)."""
        if not frames or len(frames) > 2:
            return self._error("a request is an operation and at most one frame of parameters")
        operation = frames[0].decode("utf-8", errors="replace")
        if operation not in ALLOWED_PARAMETERS:
            return self._error(f"unknown operation {operation!r}; use version, list, show, add, replace, update "
                               "or remove")
        params: Dict[str, Any] = {}
        if len(frames) == 2 and frames[1].strip():
            try:
                params = json.loads(frames[1].decode("utf-8", errors="replace"))
            except ValueError as e:
                return self._error(f"the parameters are not JSON: {e}")
            if not isinstance(params, dict):
                return self._error("the parameters must be a mapping")
        for key, value in params.items():
            if key not in ALLOWED_PARAMETERS[operation]:
                return self._error(f"{operation} takes no parameter {key!r}")
            if key in ("start", "restart", "force", "dryRun") and not isinstance(value, bool):
                return self._error(f"{key} must be true or false")
        if operation not in ("version", "list") and not isinstance(params.get("name"), str):
            return self._error(f"{operation} needs a name")
        if operation == "version":
            return self._ok(operation, "service registry, protocol version 1", folder=REGISTRY_FOLDER)
        if operation == "list":
            items = [self._item(name) for name in self.services]
            return self._ok(operation, f"{len(items)} services", folder=REGISTRY_FOLDER, services=items)
        if operation == "show":
            return self._show(params["name"])
        return self._change(operation, params)

    # ── answers ───────────────────────────────────────────────────────────

    @staticmethod
    def _error(message: str) -> Tuple[str, dict]:
        return "error", {"version": 1, "message": message}

    @staticmethod
    def _ok(operation: str, message: str, **fields: Any) -> Tuple[str, dict]:
        return "ok", {"version": 1, "operation": operation, "message": message, **fields}

    @staticmethod
    def _refuse(operation: str, name: str, message: str, problems: Optional[List[str]] = None) -> Tuple[str, dict]:
        print(f"   registry: {operation} {name} refused: {message} {problems or ''}")
        return "refused", {"version": 1, "operation": operation, "name": name, "message": message,
                           "problems": problems or []}

    def _file(self, name: str) -> str:
        origin = self.services[name][0] if name in self.services else "registered"
        return MAIN_FILE if origin == "main" else f"{REGISTRY_FOLDER}/{name}.yaml"

    def _run_state(self, name: str) -> dict:
        sim = self.sim
        loaded = name in sim.states
        return {
            "loaded": loaded,
            "state": STATE_WORDS.get(sim.states[name], "Unknown") if loaded else "NotLoaded",
            "pid": sim.pids[name] if loaded and sim.pids[name] else -1,
            "workMode": ("Manual" if sim.manual[name] else "Auto") if loaded else "",
            "restartToApply": bool(loaded and sim.restart_to_apply[name]),
        }

    def _item(self, name: str) -> dict:
        origin, definition = self.services[name]
        return {"name": name, "origin": origin, "file": self._file(name),
                "enabled": definition.get("Enabled", True) is not False, **self._run_state(name)}

    def _show(self, name: str) -> Tuple[str, dict]:
        if name not in self.services:
            return self._refuse("show", name, f"there is no service named {quoted(name)}")
        origin, definition = self.services[name]
        where = "defined in the main file" if origin == "main" else "registered"
        return self._ok("show", f"{quoted(name)} is {where}", name=name, origin=origin, file=self._file(name),
                        enabled=definition.get("Enabled", True) is not False, definition=definition,
                        yaml=emit_yaml(definition), **self._run_state(name))

    # ── changes ───────────────────────────────────────────────────────────

    def _change(self, operation: str, params: dict) -> Tuple[str, dict]:
        name = params["name"]
        file = f"{REGISTRY_FOLDER}/{name}.yaml"
        why = self._name_problem(name)
        if why:
            return self._refuse(operation, name, why)
        origin = self.services[name][0] if name in self.services else ""
        if operation == "add" and origin == "main":
            return self._refuse(operation, name, f"the main file {MAIN_FILE} defines {quoted(name)}; edit it there")
        if operation == "add" and origin == "registered":
            return self._refuse(operation, name, f"{quoted(name)} is registered already ({file}); replace or update "
                                                 "it, or remove it first")
        if operation != "add" and origin != "registered":
            return self._refuse(operation, name, f"{quoted(name)} is defined in the main file {MAIN_FILE}, which only "
                                                 "an edit of that file changes" if origin == "main"
                                else f"no service named {quoted(name)} is registered")

        if operation == "remove":
            dependents = self._dependents(name)
            if dependents and not params.get("force"):
                return self._refuse(operation, name, f"{quoted(name)} is needed by other services; change them "
                                                     "first, or remove it with force",
                                    [f"{d} depends on {quoted(name)}" for d in dependents])
            if params.get("dryRun"):
                return self._ok(operation, f"{quoted(name)} can be removed; nothing was written", name=name,
                                outcome="valid", file=file)
            return self._remove(name, file)

        if operation == "update":
            definition = copy.deepcopy(self.services[name][1])
            unset = params.get("unset") or []
            unset = [unset] if isinstance(unset, str) else unset
            changes = params.get("set") or {}
            if "ProcessName" in changes or "ProcessName" in unset:
                return self._refuse(operation, name, "ProcessName cannot be changed: register the service under its "
                                                     "new name and remove this one")
            for key in unset:
                definition.pop(key, None)
            definition.update(changes)
        else:
            definition = params.get("definition")
            if not isinstance(definition, dict):
                return self._error("definition must be a mapping of the service's keys to their values")
            definition = copy.deepcopy(definition)
        if definition.get("ProcessName", name) != name:
            return self._refuse(operation, name, "the definition names another service in ProcessName; a registered "
                                                 f"service's ProcessName is its name, {quoted(name)}")
        definition = {"ProcessName": name, **{k: v for k, v in definition.items() if k != "ProcessName"}}

        problems = self._problems(name, definition)
        if problems:
            plural = "problem" if len(problems) == 1 else "problems"
            return self._refuse(operation, name, f"the change would bring {len(problems)} {plural}; nothing was "
                                                 "written", problems)
        yaml = emit_yaml(definition)
        if params.get("dryRun"):
            return self._ok(operation, "the change is valid; nothing was written", name=name, outcome="valid",
                            file=file, yaml=yaml)
        return self._write(operation, name, file, definition, yaml, params)

    def _name_problem(self, name: str) -> str:
        if not name:
            return "the service needs a name"
        if len(name.encode()) > 31:
            return f"{quoted(name)} has {len(name.encode())} bytes; a registered service's name has at most 31"
        if not re.fullmatch(r"[A-Za-z0-9_.-]+", name):
            return f"{quoted(name)} is not a name for a registered service: use letters, digits, '_', '-' and '.' only"
        if name.startswith("."):
            return f"{quoted(name)} is not a name for a registered service: it must not start with a dot"
        if name in RESERVED_NAMES:
            return f"{quoted(name)} is reserved: pm, all, BPM, PMC, GUI and WEB cannot name a service"
        return ""

    def _dependents(self, name: str) -> List[str]:
        dependents = []
        for other, (_origin, definition) in self.services.items():
            if other == name or definition.get("Enabled", True) is False:
                continue
            depends = definition.get("DependsOn") or []
            depends = depends.split() if isinstance(depends, str) else depends
            if name in depends:
                dependents.append(other)
        return dependents

    @staticmethod
    def _path_missing(path: Any) -> bool:
        text = str(path)
        return not text.startswith("/") or text.rstrip("/").rsplit("/", 1)[-1].startswith("missing")

    def _problems(self, name: str, definition: dict) -> List[str]:
        """What the mock's validate finds in the service: its keys and values, its paths, its dependencies."""
        label = f"service {quoted(name)}"
        problems = []
        for key, value in definition.items():
            if key not in KNOWN_KEYS:
                problems.append(f"{label}: {key}: unknown key")
            elif key in TEXT_KEYS and not isinstance(value, str):
                problems.append(f"{label}: {key}: must be a text")
            elif key in INT_KEYS:
                low, high = INT_KEYS[key]
                if isinstance(value, bool) or not isinstance(value, int):
                    problems.append(f"{label}: {key}: must be a whole number")
                elif value < low or (high is not None and value > high):
                    limit = low if value < low else high
                    problems.append(f"{label}: {key}: {value} is out of range; clamped to {limit}")
            elif key in FLOAT_KEYS:
                low, high = FLOAT_KEYS[key]
                if isinstance(value, bool) or not isinstance(value, (int, float)):
                    problems.append(f"{label}: {key}: must be a number")
                elif not low <= value <= high:
                    problems.append(f"{label}: {key}: {value} is out of range; clamped to {low if value < low else high}")
            elif key in BOOL_KEYS and not isinstance(value, bool):
                problems.append(f"{label}: {key}: must be true or false")
            elif key in CHOICE_KEYS and value not in CHOICE_KEYS[key]:
                problems.append(f"{label}: {key}: must be one of {', '.join(CHOICE_KEYS[key])}")
        if "ExecutablePath" not in definition:
            problems.append(f"{label}: ProcessName and ExecutablePath are required; service ignored")
        elif self._path_missing(definition["ExecutablePath"]):
            problems.append(f"{name} ExecutablePath does not exists")
        if "Cwd" in definition and self._path_missing(definition["Cwd"]):
            problems.append(f"{name} Cwd does not exists")
        depends = definition.get("DependsOn") or []
        depends = depends.split() if isinstance(depends, str) else depends
        for dependency in depends:
            if dependency not in self.services or dependency == name:
                problems.append(f"missing dependency: {name} depends on {quoted(str(dependency))}")
            elif self._needs(str(dependency), name, set()):
                problems.append(f"dependency cycle: {name} and {dependency} need each other")
        return problems

    def _needs(self, start: str, target: str, seen: set) -> bool:
        """Whether ``start`` depends on ``target``, directly or through others."""
        if start == target:
            return True
        if start in seen or start not in self.services:
            return False
        seen.add(start)
        depends = self.services[start][1].get("DependsOn") or []
        depends = depends.split() if isinstance(depends, str) else depends
        return any(self._needs(str(d), target, seen) for d in depends)

    def _log(self, text: str) -> None:
        print(f"   registry: {text}")
        if self.journal is not None:
            self.journal.write(MockJournal.MANAGER_IDENT, self.journal.manager_pid, f"Registry: {text}")

    def _write(self, operation: str, name: str, file: str, definition: dict, yaml: str,
               params: dict) -> Tuple[str, dict]:
        sim = self.sim
        before = self.services.get(name, ("", None))[1]
        self.services[name] = ("registered", definition)
        enabled = definition.get("Enabled", True) is not False
        counts = {"added": 0, "removed": 0, "changed": 0, "kept": 0, "skipped": 0, "unchanged": len(self.services)}
        if not enabled:
            outcome = "disabled"
            message = f"{quoted(name)} is registered and switched off (Enabled: false)"
            if name in sim.states:
                sim.remove(name)
                counts["removed"] = 1
        elif name not in sim.states:
            counts["added"] = 1
            manual = definition.get("WorkMode") == "Manual"
            if operation == "add" and params.get("start") is False:
                sim.add(name, RuntimeState.UNKNOWN, manual=True)
                outcome, message = "held", f"{quoted(name)} is registered and held: start it with --start {name}"
            elif manual:
                sim.add(name, RuntimeState.UNKNOWN, manual=True)
                outcome = "manual"
                message = f"{quoted(name)} is registered; its WorkMode is Manual, so start it with --start {name}"
            else:
                sim.add(name, RuntimeState.STARTING)
                outcome, message = "starting", f"{quoted(name)} is registered and starts"
        elif before == definition:
            outcome, message = "unchanged", f"{quoted(name)} has that definition already"
        else:
            counts["changed"] = 1
            running = sim.running(name)
            if not params.get("restart"):
                sim.restart_to_apply[name] = True
                outcome = "waiting"
                message = (f"{quoted(name)} keeps running; its new definition takes effect when it restarts" if running
                           else f"{quoted(name)} takes its new definition at its next start")
            elif running:
                sim.restart(name)
                sim.restarts[name] += 1
                outcome, message = "restarting", f"{quoted(name)} restarts with its new definition"
            else:
                sim.restart_to_apply[name] = False
                outcome = "applied"
                message = f"{quoted(name)} is not running; its new definition is in place for its next start"
        self._log(f"{operation} {name}: {message}")
        return self._ok(operation, message, name=name, outcome=outcome, file=file, yaml=yaml, reload=counts)

    def _remove(self, name: str, file: str) -> Tuple[str, dict]:
        sim = self.sim
        running = sim.running(name)
        del self.services[name]
        if name in sim.states:
            sim.remove(name)
        if self.network is not None and name in self.network.dealers:
            self.network.leave(name)
        message = f"{quoted(name)} is removed" + (" and stops" if running else "")
        self._log(f"remove {name}: {message}")
        counts = {"added": 0, "removed": 1, "changed": 0, "kept": 0, "skipped": 0, "unchanged": len(self.services)}
        return self._ok("remove", message, name=name, outcome="removed", file=file, reload=counts)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pub", default="tcp://*:6667")
    parser.add_argument("--router", default="tcp://*:5557")
    parser.add_argument("--network", default="tcp://*:6669",
                        help="PUB endpoint of the network manager's status ('' for none)")
    parser.add_argument("--journal", default="tcp://*:6670",
                        help="ROUTER endpoint of the manager's journal server ('' for none)")
    parser.add_argument("--registry", default="tcp://*:6671",
                        help="ROUTER endpoint of the manager's service registry ('' for none, and no map_server)")
    parser.add_argument("--missing", action="append", default=[],
                        help="a process that sends heartbeats but never connects (repeatable)")
    parser.add_argument("--interval", type=float, default=0.5)
    parser.add_argument("--log-rate", type=float, default=DEFAULT_LOG_RATE,
                        help="journal lines a second the services and the manager write in logviewer's format "
                             "(0 for none)")
    parser.add_argument("--log-history", type=int, default=DEFAULT_LOG_HISTORY,
                        help=f"journal lines in that format written before the start (at most {MockJournal.RING})")
    parser.add_argument(
        "--no-gpu", action="store_true",
        help="report that the manager could not load the NVIDIA driver library",
    )
    args = parser.parse_args()

    ctx = zmq.Context()

    pub = ctx.socket(zmq.PUB)
    pub.bind(args.pub)
    print(f"[PUB]    bound to {args.pub}")

    network = None
    if args.network:
        net = ctx.socket(zmq.PUB)
        net.bind(args.network)
        network = MockNetwork(net, args.router.replace("*", "0.0.0.0"))
        print(f"[NET]    bound to {args.network}")

    journal = None
    if args.journal:
        journal_sock = ctx.socket(zmq.ROUTER)
        journal_sock.bind(args.journal)
        journal = MockJournal(journal_sock, manager_pid=4321, log_rate=max(args.log_rate, 0.0))
        print(f"[JOURNAL] bound to {args.journal}")

    router = ctx.socket(zmq.ROUTER)
    # Like the manager's broker: a dealer that connects under an identity in use, such as a second GUI, takes it
    # over, and a reply to an identity that is not connected fails instead of vanishing.
    router.setsockopt(zmq.ROUTER_HANDOVER, 1)
    router.setsockopt(zmq.ROUTER_MANDATORY, 1)
    router.bind(args.router)
    print(f"[ROUTER] bound to {args.router}")
    print("Expecting DEALER identity = 'GUI' (or the CLI's 'PMC', or the web page's 'WEB'), "
          "frames: 'BPM' + CommandMessage(65 B)\n")

    # simulated state: the dicts are the services' own, so services the registry adds or removes show here too
    main_file, registered = mock_definitions(PROCESSES)
    sim = MockServices(PROCESSES + (sorted(registered) if args.registry else []))
    states, pids, start_times = sim.states, sim.pids, sim.start_times
    cpu_base, mem_base, restarts, missed = sim.cpu_base, sim.mem_base, sim.restarts, sim.missed
    logged_states: Dict[str, RuntimeState] = {}  # what the mock journal last said about each

    if journal is not None:
        # The history comes before the first line of this run, as the journal is in time order.
        filling = time.monotonic()
        journal.pids = {name: pids[name] for name in sim.names if pids[name]}
        journal.fill_history(args.log_history)
        print(f"[JOURNAL] {len(journal.entries)} entries of history written in {time.monotonic() - filling:.1f} s; "
              f"{journal.log_rate:g} lines a second from now")
        journal.write(MockJournal.MANAGER_IDENT, journal.manager_pid, "Mock manager started")

    registry = None
    if args.registry:
        registry_sock = ctx.socket(zmq.ROUTER)
        registry_sock.bind(args.registry)
        registry = MockRegistry(registry_sock, sim, main_file, registered, journal, network)
        print(f"[REGISTRY] bound to {args.registry}")

    last_snap = time.time_ns()
    running = True

    def handle_sig(*_):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    poller = zmq.Poller()
    poller.register(router, zmq.POLLIN)
    if journal is not None:
        poller.register(journal.sock, zmq.POLLIN)
    if registry is not None:
        poller.register(registry.sock, zmq.POLLIN)

    print("Publishing health reports… (Ctrl+C to stop)\n")

    while running:
        # ── handle commands ──────────────────────────────────────────────
        try:
            events = dict(poller.poll(10))
        except zmq.ZMQError:
            break

        if journal is not None and journal.sock in events:
            # Every request waiting, so a reader that asks again at once, being behind, does not wait a round.
            for _ in range(20):
                try:
                    journal.answer()
                except zmq.Again:
                    break

        if registry is not None and registry.sock in events:
            try:
                registry.answer()
            except zmq.Again:
                pass
            except Exception as e:
                print(f"   registry handling error: {e}")

        if router in events:
            try:
                # ROUTER frames: [identity][empty?][…]  we take last two meaningful
                frames = router.recv_multipart(flags=zmq.NOBLOCK)
                identity = frames[0]
                # remaining frames after identity
                payload_frames = frames[1:]
                if not payload_frames:
                    continue

                # Expect: identity | "BPM" | CommandMessage
                # (some stacks put an empty delimiter, so we are flexible)
                topic = None
                payload = None
                for f in payload_frames:
                    if f == b"BPM":
                        topic = f
                    elif len(f) == COMMAND_SIZE:
                        payload = f

                print(f"← from identity={identity!r}  topic={topic!r}  "
                      f"payload={len(payload) if payload else 0} B")

                if identity not in (GUI_IDENTITY, b"PMC", WEB_IDENTITY):
                    print(f"   WARNING: expected identity 'GUI', 'PMC' or 'WEB', got {identity!r}")
                if topic != b"BPM":
                    print(f"   WARNING: expected topic 'BPM', got {topic!r}")

                if payload and len(payload) == COMMAND_SIZE:
                    cmd_msg = CommandMessage.from_buffer_copy(payload)
                    try:
                        cmd = CommandEnum(cmd_msg.command)
                    except ValueError:
                        cmd = cmd_msg.command
                    svc  = cmd_msg.ServiceName.split(b"\x00", 1)[0].decode(errors="replace")
                    cmd_args = cmd_msg.Args.split(b"\x00", 1)[0].decode(errors="replace")
                    print(f"   CMD={cmd}  ServiceName={svc!r}  Args={cmd_args!r}")

                    accepted = svc in states and cmd in (
                        CommandEnum.START, CommandEnum.STOP, CommandEnum.RESTART
                    )
                    if svc in states:
                        if cmd == CommandEnum.START:
                            sim.restart(svc)  # a waiting definition takes effect
                            print(f"   → starting {svc}")
                        elif cmd == CommandEnum.STOP:
                            states[svc] = RuntimeState.STOPPED
                            pids[svc] = 0
                            sim.manual[svc] = True  # a stop command keeps it stopped
                            print(f"   → stopped {svc}")
                        elif cmd == CommandEnum.RESTART:
                            sim.restart(svc)
                            restarts[svc] += 1
                            print(f"   → restarting {svc}")
                    if journal is not None:
                        journal.write(MockJournal.MANAGER_IDENT, journal.manager_pid,
                                      f"{cmd.name if isinstance(cmd, CommandEnum) else cmd} {svc} from "
                                      f"{identity.decode(errors='replace')}: "
                                      f"{'accepted' if accepted else 'refused'}")
                    if identity in (GUI_IDENTITY, WEB_IDENTITY):
                        # Like the manager: [BPM][b"1" accepted | b"0" refused], to GUI and WEB only.
                        try:
                            router.send_multipart([identity, b"BPM", b"1" if accepted else b"0"])
                        except zmq.ZMQError as e:
                            print(f"   reply not delivered: {e}")
                    if network is not None:
                        sender = identity.decode(errors="replace")
                        if sender not in network.dealers:
                            network.join(sender)
                        network.sent(sender)
                else:
                    print(f"   payload size mismatch "
                          f"(got {len(payload) if payload else 0}, expected {COMMAND_SIZE})")
                    if payload:
                        print(f"   hex: {payload[:32].hex(' ')}…")
            except zmq.Again:
                pass
            except Exception as e:
                print(f"   command handling error: {e}")

        # ── simulate state changes ───────────────────────────────────────
        for name in sim.names:
            if states[name] == RuntimeState.STARTING and random.random() < 0.3:
                states[name] = RuntimeState.RUNNING
                pids[name] = random.randint(10000, 20000)
                if start_times[name]:  # a service's first start is no restart
                    restarts[name] += 1
                start_times[name] = time.time_ns()
            elif states[name] == RuntimeState.RUNNING and random.random() < 0.01:
                states[name] = RuntimeState.UNHEALTHY
                missed[name] += 1
            elif states[name] == RuntimeState.UNHEALTHY and random.random() < 0.05:
                states[name] = RuntimeState.STOPPED
                pids[name] = 0

        # ── publish health array ─────────────────────────────────────────
        now = time.time_ns()
        reports = []
        for name in sim.names:
            elapsed_us = (now - last_snap) / 1000.0
            load = random.uniform(0.05, 0.6) if states[name] == RuntimeState.RUNNING else 0.0
            cpu_base[name] += int(elapsed_us * load)

            mem = mem_base[name] + random.randint(-2_000_000, 2_000_000)
            mem = max(10 * 1024 * 1024, mem)

            last_seen = now - random.randint(0, 200_000_000)
            if states[name] in (
                RuntimeState.UNKNOWN,
                RuntimeState.STOPPED,
                RuntimeState.UNHEALTHY,
            ):
                last_seen = start_times[name]

            gpu_state = GpuState.NO_DRIVER if args.no_gpu else GpuState.SAMPLED
            gpu_util = vram = 0
            if gpu_state != GpuState.SAMPLED:
                gpu_util = -1  # what the manager sends without GPU data (memory stays 0)
            elif name in GPU_USERS and states[name] == RuntimeState.RUNNING:
                vram_base, (low, high) = GPU_USERS[name]
                vram = vram_base + random.randint(-50, 50) * 1024 * 1024
                gpu_util = random.randint(low, high)

            rep = make_report(
                name=name,
                pid=pids[name],
                state=states[name],
                mem=mem,
                cpu_usec=cpu_base[name],
                start_ns=start_times[name],
                last_seen_ns=last_seen,
                missed=missed[name],
                restarts=restarts[name],
                snap_ns=now,
                gpu_state=gpu_state,
                gpu_util=gpu_util,
                vram=vram,
                restart_to_apply=sim.restart_to_apply[name],
            )
            reports.append(rep)

        last_snap = now
        pub.send(reports_to_bytes(reports))

        # ── journal: running processes write now and then, the manager logs state changes
        if journal is not None:
            # A cgroup per running process; the GPU users have a worker child next to the main process.
            journal.cgroups = {}
            for name in sim.names:
                if pids[name]:
                    cmdline = f"/opt/app/bin/{name} --config /etc/app/{name}.yaml"
                    procs = [(pids[name], mem_base[name], name[:15], cmdline)]
                    if name in GPU_USERS:
                        procs.append((pids[name] + 1, mem_base[name] // 4, f"{name[:11]}-wkr", f"{name}-worker --gpu 0"))
                    journal.cgroups[name] = procs
            for name in sim.names:
                if states[name] == RuntimeState.RUNNING and random.random() < 0.15:
                    journal.write(name, pids[name], f"{name}: cycle {random.randint(1, 99999)} done")
                if states[name] != logged_states.get(name):
                    journal.write(MockJournal.MANAGER_IDENT, journal.manager_pid,
                                  f"[{name}] is {states[name].name.title()}")
                    logged_states[name] = states[name]
            # The traffic in logviewer's format, from the services that run.
            journal.pids = {name: pids[name] for name in sim.names
                            if pids[name] and states[name] in (RuntimeState.RUNNING, RuntimeState.UNHEALTHY)}
            journal.generate()

        # ── network manager: heartbeats of the running, joins and leaves ─
        if network is not None:
            for name in sim.names:
                connected = states[name] in (RuntimeState.RUNNING, RuntimeState.UNHEALTHY)
                connected = connected and name not in args.missing
                if connected and name not in network.dealers:
                    network.join(name)
                elif not connected and name in network.dealers:
                    network.leave(name)
                if name in network.dealers and states[name] == RuntimeState.RUNNING:
                    network.sent(name)  # unhealthy ones send no heartbeat: they go quiet
            if random.random() < 0.02:
                network.not_delivered += 1
                network.event("warning", "notDelivered", "GUI -> PMC", "not delivered: PMC is not connected")
            network.publish_status_if_due()

        time.sleep(args.interval)

    print("\nShutting down…")
    pub.close(0)
    router.close(0)
    if network is not None:
        network.sock.close(0)
    if journal is not None:
        journal.sock.close(0)
    if registry is not None:
        registry.sock.close(0)
    ctx.term()


if __name__ == "__main__":
    main()
