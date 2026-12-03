#!/usr/bin/env python3
"""Rewrite the release status block in README.md.

The block sits between <!-- status:start --> and <!-- status:end -->. Before the
release date it says "Unreleased" with a countdown; from the release date on it
says "Released". Run daily by .github/workflows/release-status.yml, or by hand:

    python3 tools/release-status.py            # today
    python3 tools/release-status.py 2026-12-20 # preview another day
"""
import datetime
import pathlib
import re
import sys

VERSION = "1.0.0"
RELEASE_DATE = datetime.date(2026, 12, 24)  # Christmas Eve
README = pathlib.Path(__file__).resolve().parent.parent / "README.md"


def badge(label: str, message: str, colour: str) -> str:
    def esc(s: str) -> str:
        return s.replace("-", "--").replace("_", "__").replace(" ", "%20")
    return (f'<img alt="{label}: {message}" src="https://img.shields.io/badge/'
            f'{esc(label)}-{esc(message)}-{colour}?style=for-the-badge&labelColor=000000">')


def block(today: datetime.date) -> str:
    days = (RELEASE_DATE - today).days
    when = RELEASE_DATE.strftime("%B %-d, %Y")
    if days > 0:
        status = badge("status", "unreleased", "f0883e")
        count = badge(VERSION, "in 1 day" if days == 1 else f"in {days} days", "58a6ff")
        line = (f"<b>{VERSION} arrives on Christmas Eve, {when}.</b><br>"
                f"<sub>{'Tomorrow!' if days == 1 else f'{days} days to go.'} "
                f"Watch the repository to be told when it is out.</sub>")
    elif days == 0:
        status = badge("status", "released", "3fb950")
        count = badge(VERSION, "out today", "e5484d")
        line = (f"<b>{VERSION} is out. Merry Christmas!</b><br>"
                f'<sub>Get it from the <a href="../../releases/latest">Releases</a> page.</sub>')
    else:
        status = badge("status", "released", "3fb950")
        count = badge("version", VERSION, "58a6ff")
        line = (f"<b>{VERSION} was released on {when}.</b><br>"
                f'<sub>Get it from the <a href="../../releases/latest">Releases</a> page.</sub>')
    return ("<!-- status:start -->\n"
            f'<p align="center">\n  {status}\n  {count}\n</p>\n'
            f'<p align="center">{line}</p>\n'
            "<!-- status:end -->")


def main() -> int:
    today = (datetime.date.fromisoformat(sys.argv[1]) if len(sys.argv) > 1
             else datetime.date.today())
    text = README.read_text(encoding="utf-8")
    new, n = re.subn(r"<!-- status:start -->.*?<!-- status:end -->",
                     lambda _: block(today), text, flags=re.S)
    if n != 1:
        print("README.md: status markers not found exactly once", file=sys.stderr)
        return 1
    if new != text:
        README.write_text(new, encoding="utf-8")
        print("README.md: status updated")
    else:
        print("README.md: status already current")
    return 0


if __name__ == "__main__":
    sys.exit(main())
