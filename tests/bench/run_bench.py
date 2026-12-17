"""Run bench-pipeline against the offline mock and print one line per run.

Everything stays on 127.0.0.1; no Google account or credential is involved,
except with --live (see below).

    python run_bench.py --exe <bench-pipeline.exe> --work <scratch dir> \
        --src big --client workers=128,batch=100 --server createMs=500

--client and --server take comma separated name=value pairs that are passed on
to bench_pipeline.cpp and mock_google_h2.mjs.

--crash upload=3,download=2 kills the client 3 s into the upload, starts it
again, and kills it once more 2 s into the download. The last client has to
finish with identical files.

--live <installation>/key --ca <bundle> measures the real Google with the
accounts of an installation instead. The run directory live-<name of the data>
is always kept: root.json in it names the folder that holds everything the run
has created. Nothing is deleted on Google.
"""
import argparse
import collections
import json
import os
import pathlib
import random
import re
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent


def pairs(text):
    return [item.split("=", 1) for item in (text or "").split(",") if item]


def certificate(work, openssl):
    """A throwaway self-signed certificate that only the benchmark trusts."""
    key, cert = work / "mock-key.pem", work / "mock-cert.pem"
    if not cert.exists():
        config = work / "openssl.cnf"
        config.write_text("[req]\ndistinguished_name=dn\n[dn]\n", encoding="ascii")
        subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key),
                        "-out", str(cert), "-days", "365", "-subj", "/CN=127.0.0.1", "-addext",
                        "subjectAltName=IP:127.0.0.1", "-config", str(config)],
                       check=True, stderr=subprocess.DEVNULL)
    return key, cert


def sample_data(work, name):
    """big: incompressible media-like files; small: many mixed little files."""
    root = work / "data" / name
    if root.exists():
        return root
    if name == "big":
        root.mkdir(parents=True)
        for index, size in enumerate((90, 40, 20)):
            (root / f"video{index}.bin").write_bytes(os.urandom(size * 1000 * 1000))
    elif name == "huge":  # several index pages: one holds 187.5 MB
        root.parent.mkdir(parents=True, exist_ok=True)
        with open(root, "wb") as file:
            for _ in range(400):
                file.write(os.urandom(1000 * 1000))
    elif name == "small":
        rng = random.Random(7)
        for index in range(1500):
            folder = root / f"d{index // 100:02}" / f"s{index // 10 % 10}"
            folder.mkdir(parents=True, exist_ok=True)
            size = int(min(200000, max(60, rng.lognormvariate(8.5, 1.4))))
            half = size // 2
            (folder / f"f{index % 10}.dat").write_bytes(os.urandom(half) + (b"abcdef0123" * (size // 10 + 1))[:size - half])
    else:
        raise SystemExit(f"unknown sample data: {name}")
    return root


def argument(path, run):
    """Relative if possible: argv of the client is in the ANSI code page."""
    path, run = path.resolve(), run.resolve()
    return os.path.relpath(path, run) if path.drive == run.drive else str(path)


def run_client(args, client, run):
    environment = dict(os.environ, PATH=args.path + os.pathsep + os.environ["PATH"])
    for name, value in pairs(args.client):
        client += [f"--{name}", value]
    text = ""
    for crash in pairs(args.crash) + [None]:
        extra = [f"--crash-{crash[0]}", crash[1]] if crash else []
        result = subprocess.run(client + extra, cwd=run, env=environment, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        text += result.stdout.decode("utf-8", "replace")
        if result.returncode != 77:
            break
    (run / "client.log").write_text(text, encoding="utf-8")
    if args.verbose:
        print(text)
    lines = [line for line in text.splitlines() if re.match(r"RESULT|VERIFY|BENCH|CRASH", line)]
    for line in lines or text.splitlines()[-5:]:
        print(f"{args.label or args.client}: {line}")
    return result.returncode, text


def live(args, work):
    """The real server. Prints how often it refused something, and why."""
    source = pathlib.Path(args.src) if pathlib.Path(args.src).exists() else sample_data(work, args.src)
    run = work / f"live-{source.name}"
    (run / "certs").mkdir(parents=True, exist_ok=True)
    shutil.copy(args.ca, run / "certs" / "ca-bundle.crt")
    for name in ("uploaded", "http.log"):  # a new upload below the same root
        if not args.resume:
            (run / name).unlink(missing_ok=True)
    if not args.resume:
        shutil.rmtree(run / "downloaded", ignore_errors=True)
    code, _ = run_client(args, [args.exe, "--live", argument(pathlib.Path(args.live), run),
                                "--src", argument(source, run)], run)
    log = run / "http.log"
    found = collections.Counter()
    if log.exists():
        for line in log.read_text(encoding="utf-8", errors="replace").splitlines():
            status = re.search(r"status=(\d+)", line)
            if status:
                reason = re.search(r"\((\w+)\)\]", line)
                found[f"{status[1]} {reason[1] if reason else ''}".strip()] += 1
    print("    refused or failed:", dict(found) or "nothing")
    return code


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--src", default="big")
    parser.add_argument("--client", default="")
    parser.add_argument("--server", default="")
    parser.add_argument("--port", type=int, default=8443)
    parser.add_argument("--label", default="")
    parser.add_argument("--path", default="", help="extra directories for DLL lookup")
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--crash", default="")
    parser.add_argument("--keep", action="store_true")
    parser.add_argument("--live", default="", help="key directory of an installation: use the real Google")
    parser.add_argument("--ca", default="", help="CA bundle for --live")
    parser.add_argument("--resume", action="store_true", help="continue the previous --live run")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    work = pathlib.Path(args.work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    if args.live:
        return live(args, work)
    key, cert = certificate(work, args.openssl)
    source = pathlib.Path(args.src) if pathlib.Path(args.src).exists() else sample_data(work, args.src)
    run = work / f"run-{os.getpid()}"
    (run / "certs").mkdir(parents=True)
    shutil.copy(cert, run / "certs" / "ca-bundle.crt")

    log = open(run / "mock.log", "w", encoding="utf-8")
    command = ["node", "--max-old-space-size=2048", str(HERE / "mock_google_h2.mjs"), "--port", str(args.port),
               "--key", str(key), "--cert", str(cert)]
    for name, value in pairs(args.server):
        command += [f"--{name}", value]
    server = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
    try:
        for _ in range(100):
            if "mock ready" in (run / "mock.log").read_text(encoding="utf-8"):
                break
            if server.poll() is not None:
                raise SystemExit("mock failed: " + (run / "mock.log").read_text(encoding="utf-8"))
            time.sleep(0.1)
        client = [args.exe, "--host", f"https://127.0.0.1:{args.port}", "--src", argument(source, run)]
        code, text = run_client(args, client, run)
        for line in text.splitlines():
            if line.startswith("SERVER "):
                stats = json.loads(line[7:])
                print("    server: creates/s={createsPerSecond:.0f} lanesPeak={lanesPeak} sessions={sessions} batches={batches}"
                      " singles={singles} creates={creates} dup={duplicates} 403={rateLimited} 500={failedBatches}"
                      " sent={sent:.0f}MB".format(sent=stats["uplinkBytes"] / 1e6, **stats))
        if code:
            print(f"    exit code {code}; logs kept in {run}")
            args.keep = True
        return code
    finally:
        server.terminate()
        server.wait()
        log.close()
        if not args.keep:
            shutil.rmtree(run, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
