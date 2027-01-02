# shots.py - ai-gui in several sizes and themes, to be looked at
#
# Copyright (C) 2027 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# make gui-shots: writes PNG files into build/<type>/shots. The good ones
# are in docs/screenshots.

import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from drive import Gui  # noqa: E402

BINARY: str = sys.argv[1]
SEED: str = sys.argv[2]
OUT: str = sys.argv[3]
HERE: str = os.path.dirname(os.path.abspath(__file__))
ENV: dict[str, str] = {'CLAUDE_CODE_PATH': os.path.join(HERE, 'claude')}
ONLY: str = os.environ.get('AI_GUI_SHOT', '')


def shot(gui: Gui, name: str) -> None:
    if ONLY in name:
        gui.screenshot(os.path.join(OUT, f'{name}.png'))
        print(name, flush=True)


def main() -> int:
    os.makedirs(OUT, exist_ok=True)
    subprocess.run([SEED], check=True, stdout=subprocess.DEVNULL)
    gui: Gui = Gui([BINARY, '-p', 'claude-code'], ENV)
    gui.run('switch-session Tide')
    gui.expect('open', title='Tide tables from the harbour office', open=True)
    for theme, width, height in (('catppuccin-mocha', 1280, 800), ('catppuccin-latte', 1280, 800),
                                 ('nord', 1280, 800), ('solarized-light', 1280, 800),
                                 ('terminal', 1280, 800), ('monochrome', 1280, 800),
                                 ('catppuccin-mocha', 2560, 1380), ('catppuccin-mocha', 820, 700)):
        gui.run(f'themes {theme}')
        gui.resize(width, height)
        shot(gui, f'chat-{theme}-{width}')
    gui.run('themes catppuccin-mocha')
    gui.resize(1280, 800)
    gui.run('toggle-panel')
    shot(gui, 'panel')
    gui.run('toggle-panel')
    gui.run('split-right Shader')
    gui.expect('two', panes=2)
    shot(gui, 'split')
    gui.run('close-other-panes')
    gui.run('dashboard')
    shot(gui, 'dashboard')
    gui.run('themes catppuccin-latte')
    shot(gui, 'dashboard-latte')
    gui.run('themes catppuccin-mocha')
    gui.run('dashboard')
    gui.run('switch-session Review of pull')
    gui.expect('open', read_only=lambda text: 'headless' in text)
    shot(gui, 'headless')
    gui.run('switch-session Tide')
    for action in ('execute-command', 'switch-session', 'switch-model', 'permission-mode', 'themes',
                   'switch-provider', 'describe-bindings', 'snooze-session'):
        gui.run(action)
        shot(gui, f'prompt-{action}')
        gui.keys('ESC')
    gui.run('search-sessions berth')
    shot(gui, 'prompt-search-sessions')
    gui.keys('ESC')
    for page in ('general', 'providers', 'permissions', 'keys', 'appearance', 'notifications', 'writing',
                 'worktrees', 'usage'):
        gui.run(f'preferences {page}')
        gui.expect('open', has_dialog=True, focus=lambda name: name != '')
        shot(gui, f'preferences-{page}')
        gui.keys('ESC')
        gui.expect('closed', has_dialog=False)
    gui.run('welcome')
    shot(gui, 'welcome-1')
    for step in range(2, 8):
        gui.click('Next')
        shot(gui, f'welcome-{step}')
    gui.click('Skip')
    gui.resize(360, 720)
    shot(gui, 'narrow-chat')
    gui.run('toggle-sidebar')
    shot(gui, 'narrow-list')
    gui.run('dashboard')
    shot(gui, 'narrow-dashboard')
    return gui.close()


sys.exit(1 if main() else 0)
