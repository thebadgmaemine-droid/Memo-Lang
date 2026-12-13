#!/usr/bin/env python3
"""MemoLang playground: a local web page that runs the MemoLang binary.

    python3 web/server.py --open          # serve and open the browser
    python3 web/server.py --port 9000
    python3 web/server.py --cpu-binary build/MemoLang \\
                          --gpu-binary build-cuda/MemoLang

This one process serves the page (web/index.html) and runs the code, so
starting it is all there is to do; then open http://127.0.0.1:8080.

Two builds can be attached: the CPU one (default build/MemoLang) and the CUDA
one (default build-cuda/MemoLang, used if it exists). The page's CPU/GPU
switch picks one per run. Build the CUDA one with:
    cmake -S . -B build-cuda -G Ninja -DCMAKE_BUILD_TYPE=Release \\
          -DMEMOLANG_RUNTIME=cuda -DCMAKE_CUDA_ARCHITECTURES=native
    cmake --build build-cuda

Endpoints:
    GET  /manual       the language manual (web/manual.html)
    GET  /api/version  {"runtimes": {"cpu": "<--version>", "gpu": ...}}
    POST /api/run      {"source", "mode", "runtime": "cpu" | "gpu"}
                       -> {"stdout", "stderr", "exit", "ms", "runtime"}
Each run writes the source to a fresh temporary directory as main.memo and
runs the binary there (no shell), so diagnostics read "main.memo:3:5". GPU
runs go one at a time so they don't compete for GPU memory. Standard library
only.

It runs whatever code is posted, so it listens on 127.0.0.1 only. To share
it, use web/tunnel.sh: a Cloudflare tunnel plus --password, which every
/api/run request must send in the X-Playground-Password header.
"""

import argparse
import hmac
import json
import os
import secrets
import subprocess
import tempfile
import threading
import time
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parent

MODES = {
    "run": ["--run"],
    "baseline": ["--run", "--no-destructive"],
    "compare": ["--compare"],
    "check": [],
    "ast": ["--dump-ast"],
    "llvm": ["--emit-llvm", "-o", "-"],
}
MAX_SOURCE = 256 * 1024  # bytes
MAX_OUTPUT = 512 * 1024  # bytes per stream
TIMEOUT = 10  # seconds, not counting time spent waiting for the GPU

BINARIES: dict[str, Path] = {}    # "cpu" / "gpu" -> MemoLang binary
VERSIONS: dict[str, str] = {}     # "cpu" / "gpu" -> its --version text
GPU_LOCK = threading.Lock()       # One GPU run at a time.
RUN_SLOTS = threading.BoundedSemaphore(4)  # Runs at once; more get 429.
PASSWORD: str | None = None       # Required for /api/run when set.


def version_of(binary: Path) -> str:
    try:
        lines = subprocess.run([str(binary), "--version"], capture_output=True,
                               text=True, timeout=5).stdout.strip().splitlines()
        return " · ".join(lines) or "MemoLang"
    except (OSError, subprocess.SubprocessError):
        return "MemoLang"


def run_source(runtime: str, source: str, mode: str) -> dict:
    with tempfile.TemporaryDirectory(prefix="memolang-") as tmp:
        (Path(tmp) / "main.memo").write_text(source, encoding="utf-8")
        cmd = [str(BINARIES[runtime]), *MODES[mode], "main.memo"]
        # Only running a program touches the GPU; checking and dumping don't.
        lock = GPU_LOCK if runtime == "gpu" and mode in (
            "run", "baseline", "compare") else None
        if lock:
            lock.acquire()
        start = time.perf_counter()
        try:
            proc = subprocess.run(cmd, cwd=tmp, capture_output=True,
                                  timeout=TIMEOUT, stdin=subprocess.DEVNULL)
            out, err, code = proc.stdout, proc.stderr, proc.returncode
        except subprocess.TimeoutExpired as e:
            out, err = e.stdout or b"", (e.stderr or b"")
            err += f"\n[stopped: took longer than {TIMEOUT} s]".encode()
            code = -1
        finally:
            ms = (time.perf_counter() - start) * 1000
            if lock:
                lock.release()
    clip = lambda b: b[:MAX_OUTPUT].decode("utf-8", "replace")
    return {"stdout": clip(out), "stderr": clip(err), "exit": code,
            "ms": round(ms, 1), "runtime": runtime}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):  # quieter: one line per request
        print(f"{self.command} {self.path} -> {args[1] if len(args) > 1 else ''}")

    def send(self, status: int, body: bytes, ctype: str):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def send_json(self, status: int, obj: dict):
        self.send(status, json.dumps(obj).encode(), "application/json")

    def authorized(self) -> bool:
        if PASSWORD is None:
            return True
        given = self.headers.get("X-Playground-Password", "")
        return hmac.compare_digest(given.encode(), PASSWORD.encode())

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            self.send(200, (ROOT / "index.html").read_bytes(),
                      "text/html; charset=utf-8")
        elif self.path in ("/manual", "/manual.html"):
            self.send(200, (ROOT / "manual.html").read_bytes(),
                      "text/html; charset=utf-8")
        elif self.path == "/api/version":
            # Public, so the page knows to ask for the password.
            self.send_json(200, {"runtimes": VERSIONS,
                                 "auth": PASSWORD is not None})
        else:
            self.send(404, b"not found", "text/plain")

    def do_POST(self):
        if self.path != "/api/run":
            return self.send(404, b"not found", "text/plain")
        if not self.authorized():
            time.sleep(1)  # Slows down guessing.
            return self.send_json(401, {"error": "wrong or missing password"})
        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            length = -1
        if not 0 <= length <= MAX_SOURCE:
            return self.send_json(413, {"error": "source too large"})
        if not RUN_SLOTS.acquire(blocking=False):
            return self.send_json(429, {"error": "too many runs at once; "
                                        "try again in a moment"})
        try:
            self.handle_run(length)
        finally:
            RUN_SLOTS.release()

    def handle_run(self, length: int):
        try:
            req = json.loads(self.rfile.read(length) or b"{}")
            source = str(req["source"])
            mode = str(req.get("mode", "run"))
            runtime = str(req.get("runtime", "cpu"))
        except (ValueError, KeyError):
            return self.send_json(400, {"error": "expected {source, mode}"})
        if mode not in MODES:
            return self.send_json(400, {"error": f"unknown mode '{mode}'"})
        if runtime not in BINARIES:
            return self.send_json(400, {"error": f"no {runtime} build attached "
                                        "to this server"})
        self.send_json(200, run_source(runtime, source, mode))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--cpu-binary", "--binary", type=Path,
                    default=REPO / "build" / "MemoLang")
    ap.add_argument("--gpu-binary", type=Path,
                    default=REPO / "build-cuda" / "MemoLang")
    ap.add_argument("--open", action="store_true",
                    help="open the page in the default browser")
    ap.add_argument("--password",
                    default=os.environ.get("MEMOLANG_PLAYGROUND_PASSWORD"),
                    help="require this password to run code ('random' makes "
                         "one up and prints it). Default: "
                         "$MEMOLANG_PLAYGROUND_PASSWORD, else none")
    args = ap.parse_args()

    global PASSWORD
    if args.password == "random":
        PASSWORD = secrets.token_urlsafe(12)
    elif args.password:
        PASSWORD = args.password

    for runtime, path in (("cpu", args.cpu_binary), ("gpu", args.gpu_binary)):
        path = path.resolve()
        if path.is_file():
            BINARIES[runtime] = path
            VERSIONS[runtime] = version_of(path)
    if not BINARIES:
        raise SystemExit(
            f"No MemoLang binary at {args.cpu_binary} or {args.gpu_binary}; "
            "build it first: cmake -S . -B build && cmake --build build")
    # A binary given as the GPU one must really be a CUDA build.
    if "gpu" in VERSIONS and "cuda" not in VERSIONS["gpu"]:
        print(f"warning: {BINARIES['gpu']} is not a CUDA build "
              f"({VERSIONS['gpu']}); the GPU switch will run it anyway")

    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    url = f"http://127.0.0.1:{server.server_address[1]}"
    print(f"MemoLang playground on {url}", flush=True)
    for runtime, path in BINARIES.items():
        print(f"  {runtime}: {path}  ({VERSIONS[runtime]})", flush=True)
    if "gpu" not in BINARIES:
        print(f"  gpu: none (no binary at {args.gpu_binary})", flush=True)
    if PASSWORD is None:
        print("  password: none (fine locally; use --password before "
              "sharing a tunnel)", flush=True)
    elif args.password == "random":
        print(f"  password: {PASSWORD}", flush=True)
    else:
        print("  password: set", flush=True)
    if args.open:
        webbrowser.open(url)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
