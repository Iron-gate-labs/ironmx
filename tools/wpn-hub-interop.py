#!/usr/bin/env python3
"""Exchange files between IronMX and the independent WinPy client on loopback."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import random
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("hub_test", help="built ironmx-wpn-hub-test")
    parser.add_argument("python2")
    parser.add_argument("winpy", help="folder of the unmodified WinPy 0.1 release")
    args = parser.parse_args()
    user = str(Path(__file__).resolve().with_name("wpn-winpy-user.py"))
    test = str(Path(args.hub_test).resolve())
    with tempfile.TemporaryDirectory(prefix="wpn-hub-") as folder:
        root = Path(folder)
        content = random.Random(27).randbytes(123457)
        (root / "offered.dat").write_bytes(content)
        # WinPy always asks for full 2040-byte blocks, so its own downloads can only
        # finish a file whose size is a multiple of that.
        whole = content[:60 * 2040]
        (root / "whole.dat").write_bytes(whole)

        def run(case, mode, name, port_mode, *peer):
            iron = subprocess.Popen([test, mode, name, port_mode], cwd=root, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            relay = iron.stdout.readline().split()[1]
            other = subprocess.Popen([args.python2, user, args.winpy, relay, *peer, "--seconds", "18"], cwd=root,
                                     text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            output = iron.communicate(timeout=30)[0]
            if mode == "take":
                other.terminate()
            detail = other.communicate(timeout=25)[0]
            good = not iron.returncode and (mode == "take" or not other.returncode)
            result = root / ("offered.taken" if mode == "take" else peer[-1])
            good = good and result.read_bytes() == (content if mode == "take" else whole)
            return good, f"{'PASS' if good else 'FAIL'} {case}: {output.strip()} | {detail.strip()}"

        offered = str(root / "whole.dat")
        cases = [("IronMX downloads from WinPy", "take", "offered", "open", "serve", "winpy\\offered.dat", "offered.dat"),
                 ("WinPy downloads from IronMX", "give", offered, "open", "get", "whole", "direct.dat"),
                 ("A firewalled IronMX pushes to WinPy", "give", offered, "firewalled", "get", "whole", "pushed.dat")]
        with ThreadPoolExecutor() as pool:
            results = list(pool.map(lambda case: run(*case), cases))
        for _, text in results:
            print(text)
        raise SystemExit(0 if all(good for good, _ in results) else 1)


if __name__ == "__main__":
    main()
