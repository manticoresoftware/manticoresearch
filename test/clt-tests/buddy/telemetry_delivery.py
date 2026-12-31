"""Exercise Buddy's real telemetry transport in an isolated CLT container."""

import gzip
import http.server
import os
from pathlib import Path
import re
import socket
import ssl
import subprocess
import tempfile
import threading
import time

HOST = "telemetry.manticoresearch.com"
CONFIG = Path("/etc/manticoresearch/manticore.conf")
HOSTS = Path("/etc/hosts")
LOG = Path("/var/log/manticore/searchd.log")
# Each one is produced by this test: Buddy's start, the INSERT and the RT table
EXPECTED_METRICS = {"invocation", "command_insert", "table_rt_count"}


def run(*args, env=None):
    result = subprocess.run(args, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, timeout=30)
    if result.returncode:
        raise RuntimeError(f"{args} failed: {result.stdout}")
    return result.stdout.strip()


class Receiver(http.server.HTTPServer):
    def __init__(self, cert, key, port=443):
        super().__init__(("127.0.0.1", port), Handler)
        self.requests = 0
        self.bodies = []
        self.errors = []
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        self.socket = context.wrap_socket(self.socket, server_side=True)


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        self.server.requests += 1
        self.connection.settimeout(3)
        try:
            if self.path != "/api/v1/import/prometheus":
                raise ValueError(f"Unexpected path: {self.path}")
            if self.headers.get("Content-Encoding") != "gzip":
                raise ValueError("Missing gzip encoding")
            if self.headers.get_content_type() != "text/plain":
                raise ValueError("Unexpected content type")
            size = int(self.headers["Content-Length"])
            body = self.rfile.read(size)
            if len(body) != size:
                raise ValueError("Incomplete request")
            self.server.bodies.append(gzip.decompress(body).decode("utf-8"))
            status = 200
        except (ValueError, KeyError, TypeError, OSError, EOFError) as error:
            self.server.errors.append(str(error))
            status = 400
        self.send_response(status)
        self.send_header("Content-Length", "0")
        self.end_headers()


def received_metrics(bodies):
    found = set()
    for body in bodies:
        for line in body.splitlines():
            match = re.fullmatch(r"(\w+)_total\{(.*)\}\s+(\S+)(?:\s+\d+)?", line)
            if not match:
                continue
            name, labels, value = match.groups()
            if name not in EXPECTED_METRICS or float(value) <= 0:
                continue
            if 'collector="buddy"' not in labels:
                continue
            if name != "invocation" and not all(
                re.search(r'(?:^|,\s*)' + label + r'="[^"]+"', labels)
                for label in ("manticore_version", "buddy_version")
            ):
                continue
            found.add(name)
    return found


def wait_for(predicate, seconds, message):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.2)
    raise RuntimeError(message() if callable(message) else message)


def configure(original, cert, enabled):
    config = re.sub(r"(?m)^[ \t]*(?:buddy_path|telemetry)[ \t]*=.*\n", "", original)
    config, count = re.subn(
        r"(?m)^([ \t]*data_dir[ \t]*=[ \t]*/var/lib/manticore[ \t]*)$",
        lambda m: m[1] + f"\n    telemetry = {int(enabled)}\n"
        f"    buddy_path = manticore-executor -n -d openssl.cafile={cert} "
        "/usr/share/manticore/modules/manticore-buddy/src/main.php --telemetry-period=5",
        config,
    )
    if count != 1:
        raise RuntimeError("Could not configure Buddy in test-kit config")
    CONFIG.write_text(config)


def sql(query):
    # The test-kit client config adds --table, which overrides -B; skip it to get plain values
    return run("mysql", "--no-defaults", "-h127.0.0.1", "-P9306", "-N", "-B", "-e", query)


def check_count(expected):
    actual = sql("SELECT COUNT(*) FROM telemetry_delivery")
    if actual != str(expected):
        raise RuntimeError(f"Expected {expected} documents, got {actual}")


def main():
    original_config = CONFIG.read_text()
    original_hosts = HOSTS.read_bytes()
    env = os.environ.copy()
    env.pop("TELEMETRY", None)

    with tempfile.TemporaryDirectory(prefix="clt-telemetry-") as directory:
        os.chmod(directory, 0o755)
        cert = Path(directory) / "cert.pem"
        key = Path(directory) / "key.pem"
        run("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-subj", f"/CN={HOST}", "-addext", f"subjectAltName=DNS:{HOST}",
            "-keyout", str(key), "-out", str(cert))

        receiver = Receiver(cert, key)
        thread = threading.Thread(target=receiver.serve_forever, daemon=True)
        thread.start()
        started = False

        def start(enabled):
            nonlocal started
            configure(original_config, cert, enabled)
            LOG.unlink(missing_ok=True)
            started = True
            run("searchd", "--logdebugvv", env=env)
            wait_for(lambda: LOG.exists() and "[BUDDY] started" in LOG.read_text(errors="replace"),
                     30, "Buddy did not start")

        def stop():
            nonlocal started
            run("searchd", "--stopwait")
            started = False

        try:
            # Only the disposable container reaches this receiver. Never send
            # test telemetry to the production endpoint.
            HOSTS.write_bytes(original_hosts + f"\n127.0.0.1 {HOST}\n".encode())
            addresses = {info[4][0] for info in socket.getaddrinfo(HOST, 443, type=socket.SOCK_STREAM)}
            if addresses != {"127.0.0.1"}:
                raise RuntimeError("Telemetry hostname does not resolve exclusively to loopback")

            start(True)
            sql("CREATE TABLE telemetry_delivery (title text); "
                "INSERT INTO telemetry_delivery (id,title) VALUES (1,'hello')")
            check_count(1)
            wait_for(lambda: EXPECTED_METRICS <= received_metrics(receiver.bodies), 40,
                     lambda: f"Missing metrics: {EXPECTED_METRICS - received_metrics(receiver.bodies)}; "
                             f"POSTs: {receiver.requests}; receiver errors: {receiver.errors}")
            if receiver.errors:
                raise RuntimeError(f"Invalid telemetry requests: {receiver.errors}")
            print("TELEMETRY_DELIVERY_OK", flush=True)

            stop()
            request_count = receiver.requests
            start(False)
            sql("INSERT INTO telemetry_delivery (id,title) VALUES (2,'world')")
            # The worker checks for due snapshots every ten seconds.
            time.sleep(22)
            check_count(2)
            if not thread.is_alive() or receiver.requests != request_count:
                raise RuntimeError("Receiver stopped or received POSTs while telemetry was disabled")
            sql("DROP TABLE telemetry_delivery")
            print("TELEMETRY_DISABLED_OK", flush=True)
        except Exception:
            if LOG.exists():
                print(LOG.read_text(errors="replace")[-6000:], flush=True)
            raise
        finally:
            try:
                if started:
                    stop()
                CONFIG.write_text(original_config)
                HOSTS.write_bytes(original_hosts)
            finally:
                receiver.shutdown()
                receiver.server_close()
                thread.join(timeout=3)


if __name__ == "__main__":
    main()
