# check-gui-strings.py - words that ai-gui draws and nobody can translate
#
# Copyright (C) 2027 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: python3 -I tests/check-gui-strings.py [--self-test] [FILE...]
#
# A call that puts text on the screen must not be given a bare literal with
# a word in it: _("...") is what a translation is found by.  Only calls that
# are known to draw are looked at (SINKS, with the arguments that are text),
# so what this names is wrong, and a name, a key or a style is not named.
# Words of a static table are N_("...") there and _() where they are drawn;
# those this cannot see.
#
# Exit status: 0, or 1 when something was found.

import glob
import os
import re
import sys

TOKEN: re.Pattern[str] = re.compile(
    r'/\*.*?\*/|"(?:[^"\\\n]|\\.)*"|\'(?:[^\'\\]|\\.)+\'|[A-Za-z_]\w*|\d\w*|\s+|.', re.S)
DIRECTIVE: re.Pattern[str] = re.compile(r'^[ \t]*#(?:[^\n\\]|\\\n|\\.)*', re.M)

# the call, and which of its arguments (from 0) are text that is drawn
SINKS: dict[str, tuple[int, ...]] = {
    'gtk_label_new': (0,), 'gtk_label_set_text': (1,), 'gtk_label_set_label': (1,),
    'gtk_button_new_with_label': (0,), 'gtk_button_set_label': (1,),
    'gtk_check_button_new_with_label': (0,), 'gtk_widget_set_tooltip_text': (1,),
    'gtk_entry_set_placeholder_text': (1,), 'gtk_editable_set_text': (1,),
    'gtk_file_dialog_set_title': (1,), 'gtk_file_dialog_set_accept_label': (1,),
    'gtk_window_set_title': (1,), 'gtk_accessible_announce': (1,),
    'adw_dialog_set_title': (1,), 'adw_alert_dialog_new': (0, 1), 'adw_alert_dialog_set_body': (1,),
    'adw_alert_dialog_add_response': (2,), 'adw_alert_dialog_add_responses': (2, 4, 6),
    'adw_status_page_set_title': (1,), 'adw_status_page_set_description': (1,),
    'adw_banner_new': (0,), 'adw_banner_set_title': (1,), 'adw_banner_set_button_label': (1,),
    'adw_toast_new': (0,), 'adw_toast_set_button_label': (1,),
    'adw_button_content_set_label': (1,), 'adw_preferences_row_set_title': (1,),
    'adw_action_row_set_subtitle': (1,), 'adw_preferences_group_set_title': (1,),
    'adw_preferences_group_set_description': (1,), 'adw_preferences_page_set_title': (1,),
    'adw_tab_page_set_title': (1,),
    'ai_gui_window_toast': (1, 2), 'ai_gui_kit_say': (1, 2), 'ai_gui_kit_show_error': (1,),
    'ai_gui_kit_show_empty': (2, 3), 'ai_gui_kit_show_loading': (1,), 'ai_gui_kit_set_caption': (1,),
    'ai_gui_kit_confirm': (1, 2, 3), 'ai_gui_kit_write': (1, 2, 4), 'ai_gui_kit_ask': (2, 6),
    'ai_gui_card_new': (1,), 'ai_gui_card_button': (1,), 'ai_gui_card_text': (1,),
    'ai_gui_chat_view_notice': (1,), 'ai_gui_commands_say': (1, 2), 'ai_gui_badge_new': (0,),
    'ai_minibuffer_read': (2,), 'ai_minibuffer_read_search': (2,), 'ai_minibuffer_message': (1,),
    'composer_notice': (1, 2), 'completion_add': (1,),
}
# what wraps it, and what is another question than what is drawn
OPEN: set[str] = {'_', 'N_', 'ngettext_gui'}
# names of things, and the name of a mode as vi has it
SAME_EVERYWHERE: set[str] = {'INSERT', 'NORMAL', '-- NORMAL --', 'Jira', 'Linear', 'ai-gui'}


def has_word(body: str) -> bool:
    plain: str = re.sub(r'\\x[0-9a-fA-F]{2}|\\[0-7]{1,3}|\\.', ' ', body)
    plain = re.sub(r'%[-+ #0-9.*]*(?:l|ll|h|z)?[a-zA-Z%]', ' ', plain)
    return re.search(r'[^\W\d_]{2}', plain) is not None


def bare(text: str) -> list[tuple[int, str, str]]:
    """(line, call, literal) of every one that cannot be translated."""
    text = DIRECTIVE.sub(lambda found: re.sub(r'[^\n]', ' ', found.group(0)), text)
    calls: list[list] = []
    found: list[tuple[int, str, str]] = []
    line: int = 1
    before: str = ''
    for match in TOKEN.finditer(text):
        token: str = match.group(0)
        here: int = line
        line += token.count('\n')
        if token.startswith('/*') or token.isspace():
            continue
        if token == '(':
            calls.append([before, 0])
        elif token == ')' and calls:
            calls.pop()
        elif token == ',' and calls:
            calls[-1][1] += 1
        elif token[0] == '"' and calls and before[:1] != '"':
            name, place = calls[-1]
            body: str = token[1:-1]
            # strings that follow each other are judged by the first with a word
            if place in SINKS.get(name, ()) and has_word(body) and body not in SAME_EVERYWHERE:
                found.append((here, name, token))
        before = token
    return found


PROBES: list[tuple[str, int]] = [
    ('gtk_label_new("Hello there");', 1),
    ('gtk_label_new(_("Hello there"));', 0),
    ('gtk_label_new(busy ? "Stop" : _("Ask"));', 1),
    ('gtk_label_new("%s");', 0),
    ('gtk_label_new("\\xe2\\x80\\xa6");', 0),
    ('gtk_button_set_label(GTK_BUTTON(button), "Save");', 1),
    ('menu_add(self, menu, _("Copy"), "copy-block org");', 0),
    ('ai_gui_window_toast(self, "%s", "It is gone.");', 1),
    ('/* gtk_label_new("no"); */', 0),
    ('#define X gtk_label_new("no")\n', 0),
    ('gtk_widget_add_css_class(label, "heading");', 0),
    ('g_debug("gtk_label_new(%s)", "a word");', 0),
    ('ai_gui_kit_say(kit, _("No %s"), g_strcmp0(a, "other") == 0 ? a : b);', 0),
]


def main() -> int:
    arguments: list[str] = sys.argv[1:]
    if arguments[:1] == ['--self-test']:
        for text, want in PROBES:
            if len(bare(text)) != want:
                print(f'check-gui-strings: the check itself is broken: {text}')
                return 1
        arguments = arguments[1:]
        print('check-gui-strings: self-test OK')
    root: str = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    paths: list[str] = arguments or sorted(glob.glob(os.path.join(root, 'gui', '*.c')))
    bad: int = 0
    for path in paths:
        with open(path, encoding='utf-8') as stream:
            for line, name, literal in bare(stream.read()):
                print(f'{os.path.relpath(path, root)}:{line}: {name}() draws {literal}: write _({literal})')
                bad += 1
    if bad > 0:
        return 1
    print(f'check-gui-strings: {len(paths)} files, nothing that cannot be translated')
    return 0


if __name__ == '__main__':
    sys.exit(main())
