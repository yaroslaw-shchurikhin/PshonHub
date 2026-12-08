#!/usr/bin/env python3
"""Запуск парного самотеста с независимыми профилями и общим сервером."""

import argparse
import contextlib
import http.server
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request


SCENARIOS = {
    # Автор и зритель: просмотр плиткой, скрытая плитка, возврат, показ всем, переподключение.
    "pair": {
        "roles": ("stream", "watch"),
        "deadline": 110,
        "shots": {"20-live-dialog.png": None, "31-watching.png": "watch", "33-reconnected.png": "watch"},
    },
    # Два автора смотрят друг друга, третий участник смотрит оба эфира сразу: звук у себя, главная
    # плитка, общее видео плиткой (пауза и перемотка комнаты, удаление и возврат плитки), отдельные
    # окна эфиров (два сразу, перенос, «поверх остальных», возврат, конец эфира, закрытие окна, выход
    # из комнаты у автора А и закрытие приложения с окном у зрителя), переподключение одного эфира и
    # завершение другого.
    "multi": {
        "roles": ("multi-a", "multi-b", "multi-watch"),
        "deadline": 330,
        "shared_video": True,
        "shots": {
            "40-a-watches-b.png": "multi-a",
            "41-b-watches-a.png": "multi-b",
            "42-two-broadcasts.png": "multi-watch",
            "43-focus.png": "multi-watch",
            "57-thumb-switched.png": "multi-watch",
            "59-streams-list.png": "multi-watch",
            "44-b-reconnected.png": "multi-watch",
            "45-a-ended.png": "multi-watch",
            "46-returned.png": None,
            "53-detached-a.png": "multi-watch",
            "54-detached-b.png": "multi-watch",
            "55-detached-watch.png": None,
            "56-a-returned.png": "multi-watch",
            "58-a-detached.png": "multi-a",
        },
        # Строки журналов: окна эфиров закрываются при выходе из комнаты и при закрытии приложения.
        "logs": {
            "multi-a": ("separate window closed (watch closed)",),
            "multi-watch": ("closing 1 separate broadcast window(s) on exit", "separate window closed (application exit)"),
        },
        # Снимки с общим видео — только если ролик удалось подготовить (нужен ffmpeg).
        "shared_shots": {
            "47-shared-tile.png": "multi-watch",
            "48-shared-removed.png": "multi-watch",
            "49-shared-main.png": "multi-watch",
        },
    },
}


class RangeHandler(http.server.SimpleHTTPRequestHandler):
    """Раздача ролика с поддержкой Range: без неё mpv не может перематывать mp4 по HTTP."""

    def log_message(self, format, *args):
        pass

    def send_head(self):
        path = Path(self.translate_path(self.path))
        if not path.is_file():
            self.send_error(404)
            return None
        size = path.stat().st_size
        start, end = 0, size - 1
        match = re.fullmatch(r"bytes=(\d*)-(\d*)", self.headers.get("Range", ""))
        if match and (match.group(1) or match.group(2)):
            if match.group(1):
                start = int(match.group(1))
                end = int(match.group(2)) if match.group(2) else size - 1
            else:
                start = max(0, size - int(match.group(2)))
            end = min(end, size - 1)
            if start > end:
                self.send_error(416)
                return None
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        else:
            self.send_response(200)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(end - start + 1))
        self.end_headers()
        handle = path.open("rb")
        handle.seek(start)
        self.remaining = end - start + 1
        return handle

    def copyfile(self, source, outputfile):
        while self.remaining > 0:
            chunk = source.read(min(256 * 1024, self.remaining))
            if not chunk:
                break
            try:
                outputfile.write(chunk)
            except (BrokenPipeError, ConnectionResetError):
                break
            self.remaining -= len(chunk)


def make_shared_video(output):
    """Ролик для общего видео комнаты: 10 минут, 640×360, 30 к/с, тон 440 Гц. None — нет ffmpeg."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        print("ffmpeg не найден: шаги с общим видео пропускаются", flush=True)
        return None
    folder = output / "shared"
    folder.mkdir()
    video = folder / "shared.mp4"
    subprocess.run([ffmpeg, "-loglevel", "error", "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30",
                    "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000", "-t", "600",
                    "-c:v", "libx264", "-preset", "veryfast", "-crf", "34", "-g", "60", "-pix_fmt", "yuv420p",
                    "-c:a", "aac", "-b:a", "64k", "-movflags", "+faststart", str(video)], check=True)
    return folder


def fail(output, message):
    # В CI журналы в артефакты не попадают, поэтому при сбое печатаем их хвосты.
    for name in ("server", "stream", "watch", "multi-a", "multi-b", "multi-watch"):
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
    parser.add_argument("--scenario", choices=sorted(SCENARIOS), default="pair")
    args = parser.parse_args()
    scenario = SCENARIOS[args.scenario]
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

        shots = dict(scenario["shots"])
        shared_url = None
        if scenario.get("shared_video"):
            folder = make_shared_video(output)
            if folder:
                handler = lambda *a, **kw: RangeHandler(*a, directory=str(folder), **kw)
                httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
                threading.Thread(target=httpd.serve_forever, daemon=True).start()
                stack.callback(httpd.shutdown)
                shared_url = f"http://127.0.0.1:{httpd.server_address[1]}/shared.mp4"
                shots.update(scenario["shared_shots"])
                print(f"Общее видео: {shared_url}", flush=True)

        clients = {}
        for role in scenario["roles"]:
            env = dict(os.environ, PSHONHUB_DATA_DIR=str(output / role))
            if shared_url:
                env["PSHONHUB_SELFTEST_SHARED_URL"] = shared_url
            if os.name == "nt":
                env["PATH"] = os.pathsep.join([str(Path(env["SYSTEMROOT"]) / "System32"), env["SYSTEMROOT"]])
            clients[role] = start(role, [args.client.resolve(), "--selftest", output,
                                        "--selftest-server", f"ws://{address}/ws",
                                        "--selftest-live", role], env)
        deadline = time.monotonic() + scenario["deadline"]
        while True:
            codes = {role: process.poll() for role, process in clients.items()}
            if all(code == 0 for code in codes.values()):
                break
            if any(code not in (0, None) for code in codes.values()) or time.monotonic() >= deadline:
                fail(output, f"Самотест трансляции не завершился успешно ({codes}). Журналы: {output}")
            time.sleep(0.2)
        for name, role in shots.items():
            if not (output / name).is_file():
                fail(output, f"Нет снимка {name}. Журналы: {output}")
            if role is None:
                continue
            log = (output / f"{role}.log").read_text(encoding="utf-8", errors="replace")
            if f"live fixture visible in {name} (" not in log:
                fail(output, f"Испытательное изображение на {name} не подтверждено. Журналы: {output}")
        for role, lines in scenario.get("logs", {}).items():
            log = (output / f"{role}.log").read_text(encoding="utf-8", errors="replace")
            for line in lines:
                if line not in log:
                    fail(output, f"В журнале {role} нет строки «{line}». Журналы: {output}")
        print(f"Сценарий {args.scenario}: все клиенты завершились успешно. Журналы и снимки: {output}", flush=True)


if __name__ == "__main__":
    main()
