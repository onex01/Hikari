"""Desktop launcher for the Hikari home hub."""

import argparse
import ipaddress
import os
from pathlib import Path
import socket
import subprocess
import sys
import time
import webbrowser
from contextlib import redirect_stdout

import certifi
import imageio_ffmpeg

from home_hub import LAN, VERSION, hub_options, pairing_code, prepare_pairing, process_encoder, serve
from hub_certificate import issue_certificate


def default_host():
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
            route.connect(("1.1.1.1", 53))  # Ask the OS for the default interface without sending a packet.
            host = route.getsockname()[0]
            if any(ipaddress.IPv4Address(host) in network for network in LAN):
                return host
    except OSError:
        pass
    return ""


def configure_autostart(state, enabled, args):
    if getattr(sys, "frozen", False):
        command = [sys.executable]
    else:
        command = [sys.executable, str(Path(__file__).resolve())]
    command += ["--background", "--state", str(state), "--workers", str(args.workers)]
    if enabled and args.mode != "home":
        command += ["--mode", args.mode]
        if args.certificate:
            command += ["--certificate", str(args.certificate.resolve()), "--private-key", str(args.private_key.resolve())]
    if sys.platform == "win32":
        import winreg

        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\Microsoft\Windows\CurrentVersion\Run") as key:
            if enabled:
                winreg.SetValueEx(key, "Hikari Home Hub", 0, winreg.REG_SZ, subprocess.list2cmdline(command))
            else:
                try:
                    winreg.DeleteValue(key, "Hikari Home Hub")
                except FileNotFoundError:
                    pass
    else:
        config = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config")
        entry = config / "autostart" / "hikari-home-hub.desktop"
        if enabled:
            # Exec has its own quoting rules, independent of the shell.
            def quote(arg):
                if "\r" in arg or "\n" in arg:
                    raise ValueError("Autostart paths cannot contain line breaks.")
                escaped = "".join("\\" + c if c in '\\"`$' else c for c in arg)
                return '"' + escaped.replace("\\", "\\\\").replace("%", "%%") + '"'

            entry.parent.mkdir(parents=True, exist_ok=True)
            entry.write_text("[Desktop Entry]\nType=Application\nName=Hikari Home Hub\nTerminal=false\nExec="
                             + " ".join(map(quote, command)) + "\n", encoding="utf-8")
        else:
            entry.unlink(missing_ok=True)


def open_pairing_folder(state):
    if sys.platform == "win32":
        os.startfile(state)
    elif os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"):
        try:
            subprocess.Popen(["xdg-open", str(state)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except FileNotFoundError:
            webbrowser.open(state.as_uri())


def main():
    if sys.platform == "win32":
        default_state = Path(os.environ["LOCALAPPDATA"]) / "HikariHub"
    else:
        default_state = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share") / "hikari-hub"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version", version=VERSION.read_text().strip())
    parser.add_argument("--state", type=Path, default=default_state)
    parser.add_argument("--host", help="IPv4 address to bind")
    autostart = parser.add_mutually_exclusive_group()
    autostart.add_argument("--enable-autostart", action="store_true")
    autostart.add_argument("--disable-autostart", action="store_true")
    parser.add_argument("--background", action="store_true", help=argparse.SUPPRESS)
    args = hub_options(parser).parse_args()
    state = args.state.resolve()
    os.umask(0o077)
    try:
        if args.disable_autostart:
            configure_autostart(state, False, args)
            print("Autostart disabled.")
            return
        config = state / "home-hub.txt"
        first_run = not config.exists()
        if first_run and args.background:
            raise ValueError("Pair the hub interactively before enabling autostart.")
        if first_run and not args.host:
            detected = default_host()
            args.host = input(f"Home network IP [{detected}]: ").strip() or detected
        host = args.host or config.read_text(encoding="ascii").split()[0]
        pin = pairing_code(args)
        pairing = prepare_pairing(state, host, issue_certificate, args.mode, args.certificate, args.private_key)
        if args.enable_autostart:
            configure_autostart(state, True, args)
            print("Autostart enabled for the next user login.")
            return
        if first_run and sys.stdin.isatty():
            if input("Start Hikari Hub automatically when you sign in? [y/N] ").strip().lower() == "y":
                configure_autostart(state, True, args)
            open_pairing_folder(state)
        encode = process_encoder(imageio_ffmpeg.get_ffmpeg_exe(), certifi.where())
        if args.background:
            if sys.platform == "win32":
                import ctypes

                ctypes.windll.kernel32.FreeConsole()
            with (state / "hub.log").open("w", encoding="utf-8") as log, redirect_stdout(log):
                for attempt in range(60):
                    try:
                        serve(state, host, pairing, encode, lambda: False, args.mode, workers=args.workers)
                        break
                    except OSError as error:
                        if attempt == 59:
                            print(f"Home hub: {error}", flush=True)
                            return 1
                        time.sleep(2)  # Wi-Fi may still be joining when the user signs in.
        else:
            if args.mode == "home":
                print(f"PSP: choose Home by IP and enter {host}.", flush=True)
            serve(state, host, pairing, encode, lambda: False, args.mode, pin, args.workers)
    except (OSError, ValueError, EOFError) as error:
        parser.exit(1, f"Home hub: {error}\n")


if __name__ == "__main__":
    sys.exit(main())
