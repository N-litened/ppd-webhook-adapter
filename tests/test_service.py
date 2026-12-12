#!/usr/bin/env python3
"""Tests the program as a service, with the scripts of its output folder:
installs it, starts it, sees events arrive, stops it, starts it again and
removes it.

    python  tests\\test_service.py --folder bin\\Release       Windows, elevated
    python3 tests/test_service.py --folder build               Linux, with sudo

It changes the machine — a service, and on Linux a user and files under /etc,
/var/lib and /usr/local/bin — and puts it back. Meant for a throwaway machine.
"""

import argparse
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from mock_server import MockServer, sample_trade  # noqa: E402
from test_adapter import SECRET, Receiver, wait_for  # noqa: E402

NAME = "ppd-webhook-adapter-test"
WINDOWS = sys.platform == "win32"


def run(*command, check=True, quiet=False):
    print("$", " ".join(str(word) for word in command), flush=True)
    result = subprocess.run([str(word) for word in command], capture_output=True, text=True)
    if not quiet:
        print((result.stdout + result.stderr).strip(), flush=True)
    if check and result.returncode != 0:
        raise AssertionError(f"{command[0]} exited with {result.returncode}")
    return result


def main():
    parser = argparse.ArgumentParser(description="Tests the program as a service.")
    parser.add_argument("--folder", required=True, help="the build's output folder")
    folder = Path(parser.parse_args().folder).resolve()

    server = MockServer()
    server.start()
    receiver = Receiver()
    config = f"""
[server]
url = "ws://127.0.0.1:{server.port}"
login = 100
password = "secret"

[webhook]
url = "http://127.0.0.1:{receiver.port}/hook"
secret = "{SECRET}"

[events.trades]
"""
    if WINDOWS:
        script = lambda name: ("cmd", "/c", folder / f"{name}.cmd", NAME)
        config_file = folder / "ppd-webhook-adapter.toml"
        log = lambda: (folder / "ppd-webhook-adapter.log").read_text(encoding="utf-8", errors="replace")
        state = lambda: run("sc.exe", "query", NAME, check=False).stdout
        running, stopped = "RUNNING", "STOPPED"
        install = lambda: run(*script("install"))
        write_config = lambda: config_file.write_text(config, encoding="utf-8")
        start, stop = (lambda: run(*script("start"))), (lambda: run(*script("stop")))
        uninstall = lambda: run(*script("uninstall"))
        gone = lambda: run("sc.exe", "query", NAME, check=False).returncode != 0
    else:
        log = lambda: run("sudo", "journalctl", "-u", NAME, "--no-pager", "-n", "50", check=False, quiet=True).stdout
        state = lambda: run("systemctl", "is-active", NAME, check=False).stdout.strip()
        running, stopped = "active", "inactive"
        install = lambda: run("sudo", folder / "install.sh", "--name", NAME)
        write_config = lambda: subprocess.run(["sudo", "tee", f"/etc/{NAME}/config.toml"], input=config,
                                              text=True, check=True, stdout=subprocess.DEVNULL)
        start, stop = (lambda: run("sudo", "systemctl", "start", NAME)), (lambda: run("sudo", "systemctl", "stop", NAME))
        uninstall = lambda: run("sudo", folder / "uninstall.sh", "--name", NAME, "--purge")
        gone = lambda: not Path(f"/etc/systemd/system/{NAME}.service").exists() and not Path(f"/etc/{NAME}").exists()

    try:
        for name in ("install", "start", "stop", "uninstall") if WINDOWS else ("install", "uninstall"):
            assert (folder / f"{name}.{'cmd' if WINDOWS else 'sh'}").exists(), f"the output folder lacks {name}"
        install()
        write_config()
        start()
        assert running in state(), "the service runs"
        wait_for(lambda: server.called("subscribe"), "the service to log in", 60)
        server.put_trade(sample_trade(1))
        wait_for(lambda: len(receiver.delivered()) == 1, "an event from the service", 60)

        stop()
        assert stopped in state(), "the service is stopped"
        server.put_trade(sample_trade(2), announce=False)  # while nobody listens
        time.sleep(1)
        assert len(receiver.delivered()) == 1
        start()
        wait_for(lambda: len(receiver.delivered()) == 2, "the event of the time it was stopped", 60)
        assert [event["data"]["ticket"] for event in receiver.delivered()] == [1, 2]
        print(log())

        uninstall()
        assert gone(), "nothing of the service is left"
        print("\nthe service test passed")
    except Exception:
        print("--- the service's log ---")
        try:
            print(log())
        except Exception as error:  # the log may not exist yet
            print(f"(no log: {error})")
        uninstall() if not gone() else None
        raise
    finally:
        receiver.stop()
        server.stop()


if __name__ == "__main__":
    main()
