#!/usr/bin/env python3
"""Large files and many files on a separately supplied OpenNap 0.44 that takes 30 files from one user."""
import contextlib
import pathlib
import subprocess
import sys
import tempfile
import time

from run_opennap import listener


def run(server, client, root):
    config = root / "server"
    config.mkdir()
    (config / "users").touch()
    (config / "config").write_text("server_name localhost\nstat_server_host localhost\nmax_shared 30\n")
    (config / "motd").write_text("Loopback OpenNap test\n")
    (config / "channels").write_text('Lobby 200 Leech "Loopback lobby"\n')
    with (root / "upstream.log").open("w+") as log:
        for _ in range(5):
            with listener() as available:
                port = available.getsockname()[1]
            daemon = subprocess.Popen([server, "-r", "-l", "127.0.0.1", "-p", str(port), "-c", str(config)],
                                      stdout=log, stderr=subprocess.STDOUT)
            with contextlib.suppress(subprocess.TimeoutExpired):
                daemon.wait(timeout=1)
                continue
            break
        try:
            subprocess.run([client, "opennap-server", str(port)], check=True, timeout=45)
        except Exception:
            log.seek(0)
            print(log.read(), file=sys.stderr)
            raise
        finally:
            daemon.terminate()
            with contextlib.suppress(subprocess.TimeoutExpired):
                daemon.wait(timeout=3)
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="ironmx-opennap-large-") as temp:
        run(str(pathlib.Path(sys.argv[1]).resolve()), str(pathlib.Path(sys.argv[2]).resolve()), pathlib.Path(temp))
