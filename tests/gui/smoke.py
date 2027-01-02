# smoke.py - ai-gui, used with a keyboard in all four profiles
#
# Copyright (C) 2027 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# make gui-smoke. Every key is a real one (drive.py); the CLI is the stub
# beside this file; the conversations are seed.c's.

import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from drive import Gui  # noqa: E402

BINARY: str = sys.argv[1]
SEED: str = sys.argv[2]
HERE: str = os.path.dirname(os.path.abspath(__file__))
ENV: dict[str, str] = {'CLAUDE_CODE_PATH': os.path.join(HERE, 'claude')}


def prompt(text: str):
    return lambda value: text in (value or '')


def profile_run(profile: str, leader: list[str]) -> int:
    """What everybody does, with the keys of @profile."""
    print(f'--- {profile}')
    config: str = os.path.join(os.environ['AI_GUI_SCRATCH'], profile)
    os.makedirs(os.path.join(config, 'ai-glib'), exist_ok=True)
    with open(os.path.join(config, 'ai-glib', 'config.yaml'), 'w', encoding='utf-8') as stream:
        stream.write(f'ui:\n  keymap: {profile}\n')
    gui: Gui = Gui([BINARY, '-p', 'claude-code'], dict(ENV, XDG_CONFIG_HOME=config))
    modal: bool = profile in ('doom', 'vim')
    gui.expect('the profile', profile=profile, open=True)

    # a turn
    if modal:
        gui.keys('ESC')
        gui.expect('normal state', typing=False)
        gui.keys('i')
        gui.expect('insert state', typing=True)
    gui.type('hello there')
    gui.expect('typed', draft='hello there')
    gui.keys('RET')
    gui.expect('a turn ran', blocks=lambda n: n >= 2, busy=False, draft='')

    # M-x by name, in every profile; Ctrl+Shift+P where keys are plain
    palette: str = {'none': 'C-P', 'vim': 'ESC g :'}.get(profile, 'M-x')
    gui.keys(palette)
    gui.expect('the palette', minibuffer='prompt')
    gui.type('toggle-pan')
    gui.expect('it narrows', input='toggle-pan', selected=prompt('toggle-panel'))
    gui.keys('RET')
    gui.expect('the panel opened', minibuffer=lambda v: v != 'prompt', panel='none')
    gui.keys(palette)
    gui.type('toggle-panel')
    gui.keys('RET')
    gui.expect('and closed', panel='')

    # the leader shows what may follow
    if leader:
        if modal:
            gui.keys('ESC')
        gui.keys(leader[0])
        gui.expect('which-key', minibuffer='echo')
        gui.keys('C-g')
        gui.expect('cancelled', sequence='')
        gui.keys(' '.join(leader))
        gui.expect('switch session', prompt=prompt('session'))
        gui.type('berth')
        gui.keys('RET')
        gui.expect('went there', title='Berth planner overlaps by one hour', open=True)
    else:
        gui.keys('C-k')
        gui.expect('switch session', prompt=prompt('session'))
        gui.type('berth')
        gui.keys('RET')
        gui.expect('went there', title='Berth planner overlaps by one hour', open=True)

    # a theme is tried on the way through the list and given back
    before: str = gui.state()['theme']
    gui.run('themes')
    gui.expect('the theme prompt', minibuffer='prompt')
    gui.type('nord')
    gui.expect('a preview', theme='nord')
    gui.keys('C-g' if profile != 'none' else 'ESC')
    gui.expect('given back', theme=before)

    # stop and quit
    gui.run('new-session')
    gui.expect('a new one', title='New session', open=True)
    gui.run('focus-composer')
    if modal:
        gui.keys('ESC i')
    gui.type('slow please')
    gui.keys('RET')
    gui.expect('it works', busy=True)
    gui.run('stop')
    gui.expect('it stopped', busy=False)
    return gui.close()


def shell_run() -> int:
    """What the window itself does."""
    print('--- the window')
    gui: Gui = Gui([BINARY, '-p', 'claude-code', '--permission-mode', 'supervised'], ENV)
    gui.expect('a mode', mode='supervised')

    gui.run('permission-mode')
    gui.expect('the modes', prompt=prompt('without asking'))
    gui.keys('ESC')
    gui.keys('S-TAB')
    gui.expect('the next mode', mode='accept-edits')
    gui.run('permission-mode supervised')
    gui.expect('back', mode='supervised')

    # the mode is in the message box in words, and the meter after a turn
    gui.run('focus-composer')
    gui.type('how full')
    gui.keys('RET')
    gui.expect('a turn with usage', busy=False, access='Supervised', meter=lambda text: text != '')
    gui.run('permission-mode full-access')
    gui.expect('full access says so', access='Full access')
    gui.run('permission-mode supervised')

    gui.run('focus-composer')
    gui.type('please ask')
    gui.keys('RET')
    if gui.state()['cards']:
        gui.expect('it waits for somebody', busy=True, waiting=lambda n: n >= 2)
    gui.run('stop')
    gui.expect('stopped', busy=False)

    gui.keys('C-=')
    gui.expect('larger', zoom=110)
    gui.keys('C-0')
    gui.expect('as before', zoom=100)

    gui.run('split-right Shader')
    gui.expect('two at once', panes=2)
    gui.keys('F6')
    gui.run('close-other-panes')
    gui.expect('one', panes=1)

    gui.run('switch-session Notices')
    gui.expect('another', title='Notices to mariners, in Dutch')
    gui.run('archive-session')
    gui.expect('archived, and the next one is shown', title=lambda t: t != 'Notices to mariners, in Dutch')

    gui.run('search-sessions long s')
    gui.expect('found by what was said', minibuffer='prompt', matches=lambda n: n >= 1)
    gui.keys('RET')
    gui.expect('and opened', title='Index the 1911 city directory', open=True)

    # a thread without a window: read, answered, taken over
    gui.run('switch-session Review of pull')
    gui.expect('it can be read', title='Review of pull request 118', read_only=prompt('headless'))
    if gui.state()['cards']:
        # what it asks is here, and can be answered
        gui.run('dashboard')
        gui.run('dashboard')
        gui.expect('its question is shown', waiting=lambda n: n >= 1)
    gui.run('take-over')
    gui.expect('ours now', read_only='', open=True)
    gui.expect('never without questions', mode=lambda m: m in ('supervised', 'accept-edits'))

    gui.run('dashboard')
    gui.expect('the dashboard', dashboard=True)
    gui.run('dashboard')
    gui.expect('and back', dashboard=False)

    gui.run('preferences keys')
    gui.expect('preferences', has_dialog=True, focus=lambda name: name != '')
    gui.keys('ESC')
    gui.expect('closed', has_dialog=False)

    # a key of one's own, by pressing it
    gui.run('preferences keys')
    gui.expect('preferences', has_dialog=True, focus=lambda name: name != '')
    gui.type('toggle-panel')
    for _ in range(8):
        gui.keys('TAB')
        if gui.state()['focus'] == 'AdwActionRow':
            break
    gui.keys('RET C-M-p')
    time.sleep(1.8)
    gui.keys('ESC ESC')
    gui.expect('closed', has_dialog=False)
    gui.keys('C-M-p')
    gui.expect('the new key works', panel='none')
    gui.run('toggle-panel')

    # words in a file that is not saved are asked about
    with open(os.path.join(os.environ['AI_GUI_SCRATCH'], 'project', 'notes.txt'), 'w', encoding='utf-8') as stream:
        stream.write('one line\n')
    gui.run('new-session ' + os.path.join(os.environ['AI_GUI_SCRATCH'], 'project'))
    gui.run('files notes.txt')
    gui.expect('a file', panel='files')
    time.sleep(1)
    gui.keys('F6')
    gui.expect('the keyboard is in it', typing=True, focus=lambda name: name in ('GtkSourceView', 'GtkTextView'))
    gui.type('mine ')
    gui.expect('and not in the message', draft='')
    gui.run('close-pane')
    gui.expect('it asks', has_dialog=True)
    gui.keys('ESC')
    gui.expect('and stays', has_dialog=False, panel='files')
    gui.run('quit')
    gui.expect('so does leaving', has_dialog=True)
    gui.keys('ESC')
    gui.expect('and the window is still here', has_dialog=False, page='main')
    gui.run('toggle-panel')

    # the panels a command opens, and the path that a slow folder holds not up
    for action, panel in (('import-sessions', 'import'), ('issues', 'issues'), ('fan-out', 'fanout')):
        gui.run(action)
        gui.expect(f'{action} opens its panel', panel=panel)
    gui.run('toggle-panel')
    gui.keys('ESC')
    gui.run('focus-composer')
    gui.type('see @not')
    time.sleep(0.6)
    gui.keys('TAB')
    gui.expect('a path is completed', draft=lambda text: 'see @notes.txt' in text)
    gui.run('clear-draft')

    gui.run('zen')
    gui.expect('zen', zen=True, list=False)
    gui.run('zen')
    gui.expect('not any more', zen=False, list=True)

    gui.resize(360, 700)
    gui.expect('one thing at a time', layout='narrow', width=360)
    gui.run('toggle-sidebar')
    gui.expect('the list', list=True, conversation=False)
    gui.run('toggle-sidebar')
    gui.expect('the conversation', list=False, conversation=True)
    gui.resize(1280, 800)
    gui.expect('everything', layout='wide', list=True, conversation=True)

    unnamed: list[str] = gui.audit()
    for line in unnamed:
        gui.fail(line)
    if not unnamed:
        print('ok: every control has a name')
    return gui.close()


def link_run() -> int:
    """A link makes a draft. It never sends, and never loosens a mode."""
    print('--- a link')
    gui: Gui = Gui([BINARY, '-p', 'claude-code',
                    'ai-glib://new?prompt=Look%20at%20%E2%80%8Bthis&mode=full-access&dir=/no/such/place'], ENV)
    gui.expect('a draft', draft='Look at this', busy=False, blocks=0,
               mode=lambda m: m not in ('full-access', 'auto'),
               banner=lambda b: 'link' in b and 'invisible' in b and '/no/such/place' in b)
    subprocess.run([BINARY, 'ai-glib://new?prompt=Second'], env=dict(os.environ, **ENV), timeout=30, check=False)
    gui.expect('the same window takes the next one', draft='Second', windows=1)
    return gui.close()


def welcome_run() -> int:
    """The first start, by keyboard, with nothing configured."""
    print('--- the first start')
    config: str = os.path.join(os.environ['AI_GUI_SCRATCH'], 'first')
    places: dict[str, str] = {f'XDG_{name}_HOME': os.path.join(config, name.lower())
                              for name in ('CONFIG', 'DATA', 'STATE', 'CACHE')}
    gui: Gui = Gui([BINARY], dict(ENV, **places))
    gui.expect('the first steps', page='welcome')
    for _ in range(40):
        if gui.click('Start'):
            break
        gui.click('Next')
    gui.expect('the window', page='main', open=True)
    failed: int = gui.close()
    gui = Gui([BINARY], dict(ENV, **places))
    gui.expect('not again', page='main')
    return failed + gui.close()


def main() -> int:
    subprocess.run([SEED], check=True, stdout=subprocess.DEVNULL)
    only: str = os.environ.get('AI_GUI_SMOKE_ONLY', '')
    failed: int = 0
    for profile, leader in (('none', []), ('doom', ['SPC', 'b', 'b']), ('emacs', ['C-x', 'b']),
                            ('vim', ['g', 'b', 'b'])):
        if only in ('', profile):
            failed += profile_run(profile, leader)
    for name, run in (('shell', shell_run), ('link', link_run), ('welcome', welcome_run)):
        if only in ('', name):
            failed += run()
    print('gui-smoke: ' + ('every step passed' if failed == 0 else f'{failed} steps failed'))
    return 1 if failed else 0


sys.exit(main())
