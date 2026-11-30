# Plain sockets, no HTTP library: a client connects to a listener on 127.0.0.1 and sends a request; the server
# accepts and polls the new socket in 10 ms steps, as cpp-httplib does, for up to 6 s. Counts the rounds in which
# the request was never seen, and those in which it came late. Two ways: accept at once, and accept while another
# connection on the same listener was just closed by its client, as in the gateway's failing test.
import select
import socket
import sys
import time

REQUEST = b"GET /x HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"


def seen_after(accepted, limit_s=6.0):
    poller = select.poll()
    poller.register(accepted, select.POLLIN)
    start = time.monotonic()
    while time.monotonic() - start < limit_s:
        if poller.poll(10):
            return time.monotonic() - start
    return None


def round_trip(listener, close_one_first):
    if close_one_first:
        other = socket.create_connection(listener.getsockname())
        other_accepted, _ = listener.accept()
        other.sendall(REQUEST)
        other.close()
        other_accepted.close()
    client = socket.create_connection(listener.getsockname())
    client.sendall(REQUEST)
    accepted, _ = listener.accept()
    try:
        return seen_after(accepted)
    finally:
        accepted.close()
        client.close()


def run(label, rounds, close_one_first):
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", 0))
    listener.listen(128)
    never = late = 0
    worst = 0.0
    for _ in range(rounds):
        took = round_trip(listener, close_one_first)
        if took is None:
            never += 1
        else:
            worst = max(worst, took)
            if took > 0.1:
                late += 1
    listener.close()
    print(f"{label}: {rounds} rounds, {never} never seen within 6 s, {late} seen only after 100 ms, "
          f"slowest seen {worst * 1000:.0f} ms", flush=True)


rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 3000
run("accept at once", rounds, False)
run("after another connection closed", rounds, True)
