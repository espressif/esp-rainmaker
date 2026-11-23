#!/usr/bin/env python3
"""Exercise idle local-session reclamation on a CLI controller.

Run this against an S3 (or another non-UI) controller with at least five
online legacy local-control nodes. The first four commands fill the session
table. The fifth command must fall back to the cloud while all four sessions
are active. After the idle timeout, the same fifth node must reclaim one idle
slot and complete through LAN local control.
"""

import argparse
import re
import sys
import time

import serial


class Controller:
    def __init__(self, port_name: str, baud: int) -> None:
        self.port = serial.Serial(port_name, baudrate=baud, timeout=0.2)

    def close(self) -> None:
        self.port.close()

    def drain(self) -> None:
        deadline = time.monotonic() + 1.0
        while time.monotonic() < deadline:
            self.port.read(self.port.in_waiting or 1)

    def command(self, node_id: str, timeout: float) -> tuple[str, str, list[str]]:
        command = f"getparams {node_id}\r".encode()
        self.port.write(command)
        self.port.flush()
        lines: list[str] = []
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            raw = self.port.readline()
            if not raw:
                continue
            line = raw.decode(errors="replace").strip()
            lines.append(line)
            match = re.search(rf"getparams\s+{re.escape(node_id)}\s+via\s+(local|cloud)", line)
            if match:
                return match.group(1), line, lines
            if "Failed to get node params" in line:
                raise RuntimeError(f"{node_id}: command failed: {line}")
        raise TimeoutError(f"{node_id}: route was not reported within {timeout:.1f}s")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="Controller UART port")
    parser.add_argument(
        "--node",
        dest="nodes",
        action="append",
        required=True,
        help="Online local-control node ID. Repeat at least five times.",
    )
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--max-sessions", type=int, default=4)
    parser.add_argument(
        "--idle-seconds",
        type=int,
        default=180,
        help="SESSION_IDLE_S in the firmware under test",
    )
    parser.add_argument("--command-timeout", type=float, default=30.0)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    if len(args.nodes) < args.max_sessions + 1:
        raise SystemExit(f"pass at least {args.max_sessions + 1} --node values")

    controller = Controller(args.port, args.baud)
    try:
        controller.drain()
        active_nodes = args.nodes[: args.max_sessions]
        overflow_node = args.nodes[args.max_sessions]

        for node_id in active_nodes:
            route, _, _ = controller.command(node_id, args.command_timeout)
            print(f"{node_id}: {route}")
            if route != "local":
                raise RuntimeError(f"{node_id}: expected local route while filling slots")

        route, _, _ = controller.command(overflow_node, args.command_timeout)
        print(f"{overflow_node}: active-table route={route}")
        if route != "cloud":
            raise RuntimeError("an active session was evicted instead of using cloud fallback")

        print(f"waiting {args.idle_seconds}s for the first four sessions to become idle")
        time.sleep(args.idle_seconds + 2)

        route, _, lines = controller.command(overflow_node, args.command_timeout)
        print(f"{overflow_node}: idle-table route={route}")
        if route != "local":
            raise RuntimeError("idle session was not reclaimed for the fifth node")
        if not any("reclaiming idle local session" in line for line in lines):
            raise RuntimeError("local route succeeded without the reclamation log")

        print("PASS: live sessions were preserved, cloud fallback worked, and one idle slot was reclaimed")
        return 0
    finally:
        controller.close()


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (RuntimeError, TimeoutError, serial.SerialException) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
