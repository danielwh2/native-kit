#!/usr/bin/env python3
"""External window probe for the Linux integration test.

Reads the compositor's view of the process: whether one of its windows is mapped
(visible) and which process currently holds focus. The hidden display has its own
pointer, so the cursor line is constant. Supports sway (SWAYSOCK) and Hyprland.
"""
import json
import os
import subprocess
import sys


def sway(pid):
    tree = json.loads(subprocess.check_output(['swaymsg', '-t', 'get_tree'], text=True))
    state = {'mapped': False, 'focus': 0}

    def walk(node):
        if node.get('pid') == pid and node.get('type') in ('con', 'floating_con'):
            state['mapped'] = True
        if node.get('focused') and node.get('pid'):
            state['focus'] = node['pid']
        for child in node.get('nodes', []) + node.get('floating_nodes', []):
            walk(child)

    walk(tree)
    return state


def hyprland(pid):
    clients = json.loads(subprocess.check_output(['hyprctl', '-j', 'clients'], text=True))
    focus = 0
    active = json.loads(subprocess.check_output(['hyprctl', '-j', 'activewindow'], text=True))
    if isinstance(active, dict):
        focus = active.get('pid', 0)
    return {'mapped': any(c.get('pid') == pid for c in clients), 'focus': focus}


def main():
    assert len(sys.argv) in (2, 3)
    pid = int(sys.argv[1])
    want_visible = len(sys.argv) == 3
    if os.environ.get('SWAYSOCK'):
        state = sway(pid)
    elif os.environ.get('HYPRLAND_INSTANCE_SIGNATURE'):
        state = hyprland(pid)
    else:
        raise SystemExit('Expected SWAYSOCK or HYPRLAND_INSTANCE_SIGNATURE for display sampling')
    assert state['mapped'] == want_visible, ('visible' if want_visible else 'hidden', state)
    if not want_visible:
        assert state['focus'] != pid, 'background process holds focus'
    print(f"{state['focus']} 0.00 0.00")


if __name__ == '__main__':
    main()
