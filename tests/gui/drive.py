# drive.py - type real keys into ai-gui on a headless display and look at it
#
# Copyright (C) 2027 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# A module for the scripts beside it (smoke.py, shots.py).  Keys go through
# the headless mutter's org.gnome.Mutter.RemoteDesktop, so they pass GTK's
# own controllers, the input method and the focused widget as a keyboard's
# do.  What the window then is comes from gui/ai-gui-smoke.c.
#
# Only under tools/ai-gui-headless.sh: real input goes to whatever session
# bus this is, and that must never be a person's.  Ported from lattice's
# tests/gi/real-keys.py, same author.

import json
import os
import subprocess
import sys
import time

import gi

gi.require_version('Gio', '2.0')
from gi.repository import Gio, GLib  # noqa: E402

REMOTE: str = 'org.gnome.Mutter.RemoteDesktop'
SMOKE: str = 'org.copyleft.AiGlib.Smoke'
APP: str = 'org.copyleft.AiGlib.Gui'

NAMED: dict[str, int] = {
    'RET': 0xff0d, 'ESC': 0xff1b, 'TAB': 0xff09, 'DEL': 0xff08, 'SPC': 0x20,
    'Up': 0xff52, 'Down': 0xff54, 'Left': 0xff51, 'Right': 0xff53,
    'Home': 0xff50, 'End': 0xff57, 'Page_Up': 0xff55, 'Page_Down': 0xff56,
    'Delete': 0xffff, **{f'F{n}': 0xffbd + n for n in range(1, 13)}}
MODIFIERS: dict[str, int] = {'C': 0xffe3, 'M': 0xffe9, 'S': 0xffe1, 's': 0xffeb}


class Gui(object):
    """One ai-gui, its keyboard and its answers."""

    def __init__(self, command: list[str], env: dict[str, str] | None = None) -> None:
        if os.environ.get('AI_GUI_HEADLESS') != '1':
            sys.exit('drive.py: only under tools/ai-gui-headless.sh')
        scratch: str = os.environ['AI_GUI_SCRATCH']
        self.log_path: str = os.path.join(scratch, 'ai-gui.log')
        self.log = open(self.log_path, 'w', encoding='utf-8')
        # the CLIs somebody has installed, and their Ollama, are not for a test
        environ: dict[str, str] = {**os.environ, 'AI_GUI_SMOKE': '1', 'PATH': '/usr/bin:/usr/sbin',
                                   'OLLAMA_HOST': 'http://127.0.0.1:9', **(env or {})}
        self.proc: subprocess.Popen = subprocess.Popen(
            command, stdout=self.log, stderr=subprocess.STDOUT, env=environ,
            cwd=os.path.join(scratch, 'project'))
        self.bus: Gio.DBusConnection = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.failures: int = 0
        self.wait(lambda: self.state() is not None, 40.0, 'the window')
        path: str = self.bus.call_sync(
            REMOTE, '/org/gnome/Mutter/RemoteDesktop', REMOTE, 'CreateSession', None,
            GLib.VariantType('(o)'), Gio.DBusCallFlags.NONE, -1, None).unpack()[0]
        self.remote: str = path
        self._remote('Start', None)
        time.sleep(0.5)
        # the display makes its keyboard at the first key, which is lost
        self._key(MODIFIERS['S'])
        time.sleep(0.3)

    def _remote(self, method: str, args: GLib.Variant | None) -> None:
        self.bus.call_sync(REMOTE, self.remote, REMOTE + '.Session', method, args, None,
                           Gio.DBusCallFlags.NONE, -1, None)

    def _press(self, keysym: int, down: bool) -> None:
        self._remote('NotifyKeyboardKeysym', GLib.Variant('(ub)', (keysym, down)))

    def _key(self, keysym: int) -> None:
        self._press(keysym, True)
        self._press(keysym, False)

    def _smoke(self, method: str, args: GLib.Variant | None = None) -> tuple:
        return self.bus.call_sync(APP, '/org/copyleft/AiGlib/Smoke', SMOKE, method, args, None,
                                  Gio.DBusCallFlags.NONE, 20000, None).unpack()

    def keys(self, sequence: str, pause: float = 0.06) -> None:
        """Keys as docs/keys.org writes them: "C-x b", "M-x", "G", "S-TAB"."""
        for key in sequence.split():
            modifiers: list[int] = []
            while len(key) > 2 and key[1] == '-' and key[0] in MODIFIERS:
                modifiers.append(MODIFIERS[key[0]])
                key = key[2:]
            for code in modifiers:
                self._press(code, True)
            self._key(NAMED[key] if key in NAMED else ord(key))
            for code in reversed(modifiers):
                self._press(code, False)
            time.sleep(pause)
        time.sleep(0.12)

    def type(self, text: str) -> None:
        for character in text:
            self._key(ord(character))
            time.sleep(0.015)
        time.sleep(0.12)

    def state(self) -> dict | None:
        if self.proc.poll() is not None:
            sys.exit(f'ai-gui exited with {self.proc.returncode}:\n' + self.output())
        try:
            return json.loads(self._smoke('State')[0])
        except GLib.Error:
            return None

    def run(self, action: str) -> bool:
        done: bool = self._smoke('Run', GLib.Variant('(s)', (action,)))[0]
        time.sleep(0.15)
        return done

    def click(self, text: str) -> bool:
        done: bool = self._smoke('Click', GLib.Variant('(s)', (text,)))[0]
        time.sleep(0.15)
        return done

    def resize(self, width: int, height: int) -> None:
        # the compositor may still be answering the last one
        for _ in range(4):
            self._smoke('Resize', GLib.Variant('(ii)', (width, height)))
            time.sleep(0.5)
            if (self.state() or {}).get('width') == width:
                return

    def screenshot(self, path: str) -> None:
        # a window that is being laid out has nothing to show for a moment
        for _ in range(6):
            time.sleep(0.35)
            if self._smoke('Screenshot', GLib.Variant('(s)', (path,)))[0]:
                return
        self.fail(f'no picture at {path}')

    def audit(self) -> list[str]:
        return list(self._smoke('Audit')[0])

    def wait(self, test, seconds: float = 5.0, what: str = 'it') -> bool:
        end: float = time.monotonic() + seconds
        while time.monotonic() < end:
            if test():
                return True
            time.sleep(0.05)
        self.fail(f'waited {seconds:.0f} s for {what}')
        return False

    def expect(self, what: str, **members: object) -> None:
        """The state has @members; a callable is asked about the value."""
        last: dict = {}

        def matches() -> bool:
            nonlocal last
            last = self.state() or {}
            return all(want(last.get(name)) if callable(want) else last.get(name) == want
                       for name, want in ((n.replace('_', '-'), w) for n, w in members.items()))

        end: float = time.monotonic() + 4.0
        while time.monotonic() < end:
            if matches():
                print(f'ok: {what}')
                return
            time.sleep(0.05)
        got: dict = {n: last.get(n.replace('_', '-')) for n in members}
        self.fail(f'{what}: {got}')

    def fail(self, text: str) -> None:
        self.failures += 1
        print(f'FAILED: {text}', flush=True)

    def output(self) -> str:
        self.log.flush()
        with open(self.log_path, encoding='utf-8', errors='replace') as stream:
            return stream.read()

    def close(self) -> int:
        """Ends it, and counts what GTK and GLib complained about."""
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(15)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.fail('did not end')
        for line in self.output().splitlines():
            # GDK's own words about when the headless compositor says a frame
            # was shown; nothing ai-gui does, and a busy machine brings it out.
            if 'gdk_frame_timings_presented' in line:
                continue
            if 'CRITICAL' in line or 'WARNING' in line or 'ERROR: AddressSanitizer' in line:
                self.fail(line)
        return self.failures
