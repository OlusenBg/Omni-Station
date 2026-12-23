#!/usr/bin/env python3
"""Checks the launcher's language files against en.txt - 0.9.0 (agent Y).

    python3 tools/lang/check-lang.py        exit code 1 when a file has a problem

Every assets/lang/<code>.txt must have exactly en.txt's keys (none missing, none extra, none twice),
each translation the same {} placeholders as its key, no empty translation, and a '#' header
line saying it was machine-made (all files but en.txt). Missing lines would fall back to English
on the PS4, but a shipped file should be complete.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
LANG = os.path.join(os.path.dirname(os.path.dirname(HERE)), "assets", "lang")
CODES = ["en", "zh", "hi", "es", "ar", "fr", "it", "bn", "pt", "ru", "id", "ur", "de", "ja", "tr", "ko"]
PLACEHOLDER = re.compile(r"\{\d*\}")


def split(line):
    """'key = value' at the first ' = ' that isn't escaped (keys write '=' as '\\=')."""
    i = 0
    while True:
        j = line.find(" = ", i)
        if j < 0:
            return None
        if j == 0 or line[j - 1] != "\\" or (j >= 2 and line[j - 2] == "\\"):
            return line[:j].strip(), line[j + 3:].strip()
        i = j + 1


def load(path):
    entries, header, problems = {}, [], []
    with open(path, encoding="utf-8") as f:
        for n, raw in enumerate(f, 1):
            line = raw.rstrip("\n").rstrip("\r")
            if not line.strip():
                continue
            if line.startswith("#"):
                header.append(line)
                continue
            kv = split(line)
            if not kv:
                problems.append(f"line {n}: no ' = '")
                continue
            key, value = kv
            if key in entries:
                problems.append(f"line {n}: key twice: {key[:60]}")
            entries[key] = value
    return entries, header, problems


def main():
    en, _, problems = load(os.path.join(LANG, "en.txt"))
    bad = len(problems)
    for p in problems:
        print("en.txt:", p)
    for code in CODES[1:]:
        path = os.path.join(LANG, code + ".txt")
        if not os.path.exists(path):
            print(f"{code}.txt: missing file")
            bad += 1
            continue
        entries, header, problems = load(path)
        if not any("machine" in h.lower() for h in header):
            problems.append("no '# ... machine-made' header line")
        for key in en:
            if key not in entries:
                problems.append(f"missing: {key[:70]}")
            elif not entries[key]:
                problems.append(f"empty: {key[:70]}")
            elif len(PLACEHOLDER.findall(key)) != len(PLACEHOLDER.findall(entries[key])):
                problems.append(f"placeholders differ: {key[:50]} -> {entries[key][:50]}")
            elif key.count("\\n") != entries[key].count("\\n"):
                problems.append(f"line breaks differ (\\n): {key[:60]}")
        for key in entries:
            if key not in en:
                problems.append(f"not in en.txt: {key[:70]}")
        for p in problems:
            print(f"{code}.txt: {p}")
        bad += len(problems)
        print(f"{code}.txt: {len(entries)} lines, {'ok' if not problems else str(len(problems)) + ' problems'}")
    print("all language files ok" if not bad else f"{bad} problems")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
