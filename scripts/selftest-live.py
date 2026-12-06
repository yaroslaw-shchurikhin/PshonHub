#!/usr/bin/env python3
"""Запуск парного самотеста с независимыми профилями и общим сервером."""

import argparse
import contextlib
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request


def fail(output, message):
    # В CI журналы в артефакты не попадают, поэтому при сбое печатаем их хвосты.
    for name in ("server", "stream", "watch"):
        log = output / f"{name}.log"
        if log.is_file():
            lines = log.read_text(encoding="utf-8", errors="replace").splitlines()
            print(f"--- {name}.log (последние строки)", flush=True)
            print("\n".join(lines[-60:]), flush=True)
    raise SystemExit(message)


def main():
    # Консоль Windows по умолчанию в cp1252: без этого print с кириллицей падает.
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("client", type=Path)
    parser.add_argument("server", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    parent = args.output.resolve()
    parent.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="run-", dir=parent))
    print(f"Журналы и снимки: {output}", flush=True)

    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    address = f"127.0.0.1:{port}"

    with contextlib.ExitStack() as stack:
        def start(name, command, env=None):
            log = stack.enter_context((output / f"{name}.log").open("w"))
            process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, env=env)

            def stop():
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()

            stack.callback(stop)
            return process

        server = start("server", [args.server.resolve(), "--listen", "127.0.0.1", "--port", str(port),
                                  "--data-dir", output / "server"])
        deadline = time.monotonic() + 10
        while True:
            try:
                with urllib.request.urlopen(f"http://{address}/health", timeout=1) as response:
                    if response.status == 200:
                        break
            except OSError:
                if server.poll() is not None or time.monotonic() >= deadline:
                    fail(output, f"Сервер не запустился. Журнал: {output / 'server.log'}")
                time.sleep(0.1)

        clients = {}
        for role in ("stream", "watch"):
            env = dict(os.environ, PSHONHUB_DATA_DIR=str(output / role))
            if os.name == "nt":
                env["PATH"] = os.pathsep.join([str(Path(env["SYSTEMROOT"]) / "System32"), env["SYSTEMROOT"]])
            clients[role] = start(role, [args.client.resolve(), "--selftest", output,
                                        "--selftest-server", f"ws://{address}/ws",
                                        "--selftest-live", role], env)
        deadline = time.monotonic() + 110
        while True:
            codes = {role: process.poll() for role, process in clients.items()}
            if codes == {"stream": 0, "watch": 0}:
                break
            if any(code not in (0, None) for code in codes.values()) or time.monotonic() >= deadline:
                fail(output, f"Самотест трансляции не завершился успешно ({codes}). Журналы: {output}")
            time.sleep(0.2)
        watch_log = (output / "watch.log").read_text(encoding="utf-8", errors="replace")
        for name in ("20-live-dialog.png", "31-watching.png", "33-reconnected.png"):
            if not (output / name).is_file():
                fail(output, f"Нет снимка {name}. Журналы: {output}")
            if name != "20-live-dialog.png" and f"live fixture visible in {name} (" not in watch_log:
                fail(output, f"Испытательное изображение на {name} не подтверждено. Журналы: {output}")


if __name__ == "__main__":
    main()
