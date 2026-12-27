"""An independent control peer for SlavaNap metadata and uploader slot limits."""
import pathlib
import socket
import subprocess
import sys
import tempfile

from run_opennap import exact, receive, send, wait_for


def run(binary, profile):
    root = profile / "share"
    root.mkdir()
    payload = b"controlled payload"
    for name in ("track example.mp3", "second example.mp3"):
        (root / name).write_bytes(payload)

    def settings(*args):
        subprocess.run([binary, "--state-dir", str(profile), *args], check=True,
                       stdout=subprocess.DEVNULL)

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(4)
        settings("add-server", "127.0.0.1", str(listener.getsockname()[1]), "Slava fixture", "iron")
        settings("add-share", str(root))
        settings("transfer-limits", "0", "1")
        console = subprocess.Popen(
            [binary, "--state-dir", str(profile), "console", "1", "--allow-unencrypted", "--loopback"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )

        def command(line):
            console.stdin.write(line + "\n")
            console.stdin.flush()

        try:
            command("testpass")
            socket_peer, _ = listener.accept()
            with socket_peer:
                socket_peer.settimeout(4)
                kind, login = receive(socket_peer)
                assert kind == 2 and login.startswith("iron testpass 0 ")
                send(socket_peer, 3, "iron@example.invalid")
                send(socket_peer, 621, "VERSION SlavaNap 2.0.0")
                wait_for(socket_peer, 214)
                command("publish direct")
                data_port = int(wait_for(socket_peer, 703))
                advertised = [wait_for(socket_peer, 100) for _ in range(2)]
                assert any(line.startswith('"share\\track example.mp3" ') for line in advertised), advertised
                ticket = 'alice "share\\track example.mp3"'
                send(socket_peer, 607, ticket)
                assert wait_for(socket_peer, 608) == ticket
                # The same request again is the same upload, so it is answered again.
                send(socket_peer, 607, ticket)
                assert wait_for(socket_peer, 608) == ticket
                # One upload per user, so another file is refused until this one ends.
                second = 'alice "share\\second example.mp3"'
                send(socket_peer, 607, second)
                refusal = wait_for(socket_peer, 619)
                assert refusal == second + " 1", refusal
                with socket.create_connection(("127.0.0.1", data_port), timeout=4) as peer:
                    assert exact(peer, 1) == b"1"
                    peer.sendall(b'GETalice "share\\track example.mp3" 0')
                    assert exact(peer, len(str(len(payload)))) == str(len(payload)).encode()
                    assert exact(peer, len(payload)) == payload
                    assert peer.recv(1) == b""
                wait_for(socket_peer, 220)
                wait_for(socket_peer, 221)
                send(socket_peer, 607, second)
                assert wait_for(socket_peer, 608) == second
                command("search-slava track")
                assert wait_for(socket_peer, 200).endswith(" SHOW_QUEUE SHOW_SOFTWARE")
                send(socket_peer, 201,
                     '"remote.mp3" 00000000000000000000000000000000 16 128 44100 60 '
                     'peer 16777343 7 2 "Slava fixture peer"')
                send(socket_peer, 202, "")
                command("unpublish")
                wait_for(socket_peer, 110)
                send(socket_peer, 607, ticket)
                socket_peer.settimeout(0.3)
                try:
                    unexpected = receive(socket_peer)
                except TimeoutError:
                    pass
                else:
                    raise AssertionError(f"Withdrawing the snapshot did not silence the offer: {unexpected}")
                command("quit")
            output, errors = console.communicate(timeout=5)
            assert console.returncode == 0, errors
            assert "[queue 2] [client Slava fixture peer]" in output, output
        finally:
            if console.poll() is None:
                console.kill()
                console.wait()
    print("Independent control peer verified independent upload, per-user rejection, withdrawal and Slava metadata")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="ironmx-transfer-peer-") as tmp:
        run(str(pathlib.Path(sys.argv[1]).resolve()), pathlib.Path(tmp))
