# conversation.py - a conversation with real keys and a real pointer
#
# Copyright (C) 2027 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: tools/ai-gui-headless.sh python3 -I tests/gui/conversation.py <build dir>
#
# ai-gui with the scripted ACP agent of tests/fixtures: no model, no
# network.  Keys and clicks go through the compositor.  What the agent was
# told is in its requests.log, and that is what is checked: a yes that
# reached it was given, a word that did not was not.
#
# Exit status: 0, or 1 when a check failed.

import json
import os
import shutil
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive  # noqa: E402
from gi.repository import GLib  # noqa: E402

BTN_LEFT: int = 0x110
TEXT: str = ('send {"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"s1","update":'
             '{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":%s}}}}')
HELLO: list[str] = [
    'read', 'send {"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1,"agentCapabilities":{}}}',
    'read', 'send {"jsonrpc":"2.0","id":2,"result":{"sessionId":"s1"}}', 'read']
DONE: str = 'send {"jsonrpc":"2.0","id":3,"result":{"stopReason":"end_turn"}}'
ASK: str = ('send {"jsonrpc":"2.0","id":"p1","method":"session/request_permission","params":{"sessionId":"s1",'
            '"toolCall":{"toolCallId":"c1","title":"Run rm -rf build","kind":"execute",'
            '"rawInput":{"command":"rm -rf build"}},"options":['
            '{"optionId":"yes","name":"Allow","kind":"allow_once"},'
            '{"optionId":"no","name":"Refuse","kind":"reject_once"}]}}')


class Agent(object):
    """The scripted agent: one directory, one script for the next turn."""

    def __init__(self, scratch: str, root: str) -> None:
        self.directory: str = os.path.join(scratch, 'agent')
        os.makedirs(self.directory, exist_ok=True)
        self.command: str = os.path.join(self.directory, 'agent.bash')
        shutil.copy(os.path.join(root, 'tests', 'fixtures', 'fake-acp-agent.bash'), self.command)
        os.chmod(self.command, 0o755)
        # the same program signs in when it is told to, as ACP has it
        player: str = self.command
        self.command = os.path.join(self.directory, 'ferry-agent')
        self.signed: str = os.path.join(self.directory, 'signed-in')
        with open(self.command, 'w', encoding='utf-8') as stream:
            stream.write('#!/bin/bash\nif [[ "$1" == "--login" ]]\nthen\n'
                         f'\techo "Welcome back, Ada."\n\techo "$LOGIN_MODE" > {self.signed!r}\n\texit 0\nfi\n'
                         f'exec {player!r} "$@"\n')
        os.chmod(self.command, 0o755)

    def script(self, lines: list[str]) -> None:
        log: str = os.path.join(self.directory, 'requests.log')
        if os.path.exists(log):
            os.unlink(log)
        with open(os.path.join(self.directory, 'script'), 'w', encoding='utf-8') as stream:
            stream.write('\n'.join(lines) + '\n')

    def requests(self) -> list[dict]:
        try:
            with open(os.path.join(self.directory, 'requests.log'), encoding='utf-8') as stream:
                return [json.loads(line) for line in stream if line.strip()]
        except FileNotFoundError:
            return []

    def prompt(self) -> str:
        for request in self.requests():
            if request.get('method') == 'session/prompt':
                return ''.join(part.get('text', '') for part in request['params']['prompt'])
        return ''

    def outcome(self) -> dict | None:
        for request in self.requests():
            if request.get('id') == 'p1':
                return request['result']['outcome']
        return None


class Hand(object):
    """A pointer, moved as a mouse moves it."""

    def __init__(self, gui: drive.Gui) -> None:
        self.gui: drive.Gui = gui
        self.x: float = 0.0
        self.y: float = 0.0
        gui._remote('NotifyPointerMotionRelative', GLib.Variant('(dd)', (-10000.0, -10000.0)))
        time.sleep(0.2)

    def to(self, x: float, y: float) -> None:
        self.gui._remote('NotifyPointerMotionRelative', GLib.Variant('(dd)', (x - self.x, y - self.y)))
        self.x, self.y = x, y
        time.sleep(0.15)

    def press(self) -> None:
        for down in (True, False):
            self.gui._remote('NotifyPointerButton', GLib.Variant('(ib)', (BTN_LEFT, down)))
            time.sleep(0.03)
        time.sleep(0.15)


def check(gui: drive.Gui, what: str, test: bool) -> None:
    if test:
        print(f'ok: {what}', flush=True)
    else:
        gui.fail(what)


def main() -> int:
    if len(sys.argv) != 2:
        sys.exit('usage: conversation.py <build dir>')
    build: str = os.path.abspath(sys.argv[1])
    root: str = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    scratch: str = os.environ['AI_GUI_SCRATCH']
    shots: str = os.environ.get('AI_GUI_DEMONSTRATE', scratch)
    agent: Agent = Agent(scratch, root)
    gui: drive.Gui = drive.Gui([os.path.join(build, 'bin', 'ai-gui'), '-p', 'acp'],
                               {'AI_ACP_COMMAND': agent.command, 'FAKE_ACP_DIR': agent.directory})

    # typed, sent with Enter, answered
    agent.script(HELLO + [TEXT % '"Hello **there**."', DONE])
    gui.type('Hi')
    gui.keys('S-RET')
    gui.type('- one')
    gui.keys('S-RET')
    gui.type('two')
    gui.keys('RET')
    gui.wait(lambda: agent.prompt() != '', 8.0, 'the prompt')
    check(gui, 'Shift+Enter goes on with the list', 'Hi\n- one\n- two' in agent.prompt())
    time.sleep(0.6)
    check(gui, 'the answer can be quoted', gui.run('quote-block'))
    gui.keys('C-a')
    gui.keys('DEL')

    # asked: a click within the first moment is not an answer, one after is
    agent.script(HELLO + [ASK, 'read', TEXT % '"Done."', DONE])
    gui.type('clean up')
    gui.keys('RET')
    gui.wait(lambda: gui.click('Allow once') or gui.click('Allow'), 8.0, 'the question')
    check(gui, 'a press at once is no answer', agent.outcome() is None)
    gui.keys('RET')
    gui.keys('SPC')
    check(gui, 'nor is a key meant for the message', agent.outcome() is None)
    gui.screenshot(os.path.join(shots, 'asked.png'))
    time.sleep(0.5)
    gui.keys('M-y')
    gui.wait(lambda: agent.outcome() is not None, 4.0, 'the answer')
    check(gui, 'Alt+y allows it once', (agent.outcome() or {}).get('optionId') == 'yes')
    time.sleep(0.5)
    gui.keys('C-a')
    gui.keys('DEL')

    # refused, with the key
    agent.script(HELLO + [ASK, 'read', TEXT % '"As you like."', DONE])
    gui.type('again')
    gui.keys('RET')
    gui.wait(lambda: len(agent.requests()) >= 3, 8.0, 'the turn')
    time.sleep(1.0)
    gui.keys('M-n')
    gui.wait(lambda: agent.outcome() is not None, 4.0, 'the refusal')
    check(gui, 'Alt+n refuses it', (agent.outcome() or {}).get('optionId') == 'no')
    time.sleep(0.5)

    # during a turn: the queue, and the newest of it back with Up
    agent.script(HELLO + ['sleep 4', TEXT % '"Slow."', DONE])
    gui.type('slow')
    gui.keys('RET')
    gui.wait(lambda: agent.prompt() != '', 8.0, 'the slow turn')
    gui.type('next thing')
    gui.keys('RET')
    time.sleep(0.3)
    check(gui, 'it is queued', gui.click('Hold these back'))
    gui.screenshot(os.path.join(shots, 'queued.png'))
    gui.keys('Up')
    time.sleep(0.2)
    check(gui, 'Up in an empty box takes it back', not gui.click('Do not send it'))
    gui.run('clear-draft')
    gui.run('stop')
    time.sleep(0.6)

    # signed out: the agent's own way in, named first and run on a yes
    agent.script([
        'read', 'send {"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1,"agentCapabilities":{},"authMethods":['
        '{"id":"tty","name":"Sign in to Ferry","description":"Asks who you are.","type":"terminal","args":["--login"],'
        '"env":{"LOGIN_MODE":"here"}}]}}',
        'read', 'send {"jsonrpc":"2.0","id":2,"error":{"code":-32000,"message":"Authentication required"}}', 'eof'])
    gui.type('who am I')
    gui.keys('RET')
    # the queue was held back above; the button lets it go once the turn ended
    gui.wait(lambda: gui.click('Send what is queued'), 8.0, 'the end of the slow turn')
    gui.wait(lambda: gui.click('How to sign in'), 10.0, 'the way to sign in')
    offered: dict = agent.requests()[0]['params']['clientCapabilities']
    check(gui, 'the agent is told of the terminal', offered.get('auth') == {'terminal': True})
    time.sleep(0.5)
    gui.screenshot(os.path.join(shots, 'sign-in.png'))
    check(gui, 'nothing is run before the yes', not os.path.exists(agent.signed))
    if gui.click('Run it here'):
        gui.wait(lambda: os.path.exists(agent.signed), 8.0, 'the sign-in')
        time.sleep(0.8)
        with open(agent.signed, encoding='utf-8') as stream:
            check(gui, 'it has what the agent asked for', stream.read().strip() == 'here')
        gui.screenshot(os.path.join(shots, 'signed-in.png'))
        agent.script(HELLO + [TEXT % '"You are Ada."', DONE])
        check(gui, 'the turn can be sent again from there', gui.click('Send the last message again'))
        gui.wait(lambda: 'who am I' in agent.prompt(), 8.0, 'the turn again')
        time.sleep(0.5)
        gui.run('toggle-panel')
    else:
        # built without VTE: the command is there to copy
        check(gui, 'the command can be copied', gui.click('Copy it'))
    time.sleep(0.4)

    # a secret goes in a file: there for the agent, gone with the program
    secret: str = '16C7e42F292c6912E7710c838347Ae178B4a'
    agent.script(HELLO + [TEXT % '"Read it."', DONE])
    gui.type('use ghp_' + secret)
    gui.keys('RET')
    gui.wait(lambda: gui.click('Secure'), 4.0, 'the question about the secret')
    time.sleep(0.6)
    gui.keys('RET')
    gui.wait(lambda: '/' in agent.prompt(), 8.0, 'the prompt that names the file')
    named: str = agent.prompt()[agent.prompt().index('/'):].split()[0].rstrip('"\'`>).,')
    time.sleep(0.5)
    check(gui, 'the message has no secret in it', secret not in agent.prompt())
    try:
        with open(named, encoding='utf-8') as stream:
            check(gui, 'the agent can read the file it names', secret in stream.read())
    except OSError as error:
        gui.fail(f'the agent cannot read the file: {error}')

    # the pointer: a block's toolbar, and the message box again
    hand: Hand = Hand(gui)
    state: dict = gui.state() or {}
    hand.to(state['width'] * 0.6, state['height'] * 0.3)
    gui.screenshot(os.path.join(shots, 'hover.png'))
    check(gui, 'the toolbar is under the pointer', gui.click('More'))
    time.sleep(0.3)
    gui.screenshot(os.path.join(shots, 'menu.png'))
    gui.keys('ESC')
    gui.keys('M-Up')
    time.sleep(0.2)
    gui.screenshot(os.path.join(shots, 'cursor.png'))

    # everything that can be pressed says what it does
    for line in gui.audit():
        if 'outside' not in line and 'GtkWindowControls' not in line:
            gui.fail(line)
    failures: int = gui.close()
    if os.path.exists(named):
        print(f'FAILED: {named} is still there')
        failures += 1
    return 1 if failures > 0 else 0


if __name__ == '__main__':
    sys.exit(main())
