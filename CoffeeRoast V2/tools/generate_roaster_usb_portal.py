#!/usr/bin/env python3
"""Refresh only the shared controller component in the verified public USB shell.

The shell and public runtime retain their independent USB/reconnect/history fixes.
Both are CSP-compatible external assets, not another inline device runtime.
"""
from pathlib import Path
import argparse
from sync_machine_settings import ROOT, render, sync

SOURCE = ROOT / 'firmware/standalone-v2/web/device-ui.html'
PUBLIC = ROOT / 'CoffeeRoast V2'


def build() -> str:
    return render(SOURCE, PUBLIC)['roaster.html']


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, default=PUBLIC / 'roaster.html')
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    if args.output == PUBLIC / 'roaster.html':
        files = sync(SOURCE, PUBLIC, args.check)
        content = files['roaster.html']
    else:
        content = build()
        if args.check:
            if not args.output.exists() or args.output.read_text() != content:
                raise SystemExit(f'generated portal is stale: {args.output}')
        else:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(content)
    print(f'USB portal: {len(content.encode("utf-8"))} bytes')


if __name__ == '__main__':
    main()
