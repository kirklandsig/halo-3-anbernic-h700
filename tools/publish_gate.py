#!/usr/bin/env python3
"""Refuse to publish what must not leave this machine. Run on the public repository's working tree before every
commit (tools/publish_sync.sh does):
  publish_gate.py REPO_DIR [PRIVATE_WORDS_FILE]
PRIVATE_WORDS_FILE (kept outside the repository): one word or name per line that must never appear (case-insensitive).
Fails (exit 1) on: those words, Windows and /home user paths, private network addresses, e-mail addresses other than
GitHub no-reply ones, access tokens, game-derived files (shader sources translated from the game, packs, maps, disc
images, raw frame dumps), binaries and files over 8 MB."""
import os
import re
import sys

ROOT = sys.argv[1]
patterns = [
    (re.compile(r'(?i)[a-z]:[/\\]users[/\\]'), 'a Windows user path'),
    (re.compile(r'(?i)/mnt/[a-z]/users/'), 'a WSL Windows path'),
    (re.compile(r'/home/(?!<)[a-z_][a-z0-9_-]*'), 'a /home path'),
    (re.compile(r'\b192\.168\.\d{1,3}\.\d{1,3}\b'), 'a private network address'),
    (re.compile(r'\b10\.\d{1,3}\.\d{1,3}\.\d{1,3}\b'), 'a private network address'),
    (re.compile(r'\b172\.(1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3}\b'), 'a private network address'),
    (re.compile(r'\bgh[pousr]_[A-Za-z0-9]{20,}'), 'a GitHub token'),
]
if len(sys.argv) > 2:
    for word in open(sys.argv[2], encoding='utf-8'):
        word = word.strip()
        if word and not word.startswith('#'):
            patterns.append((re.compile(re.escape(word), re.I), 'a private word'))
EMAIL = re.compile(r'[A-Za-z0-9._%+-]*[A-Za-z0-9][A-Za-z0-9._%+-]*@[A-Za-z0-9.-]+\.[A-Za-z]{2,}')
EMAIL_OK = re.compile(r'@users\.noreply\.github\.com$')
FORBIDDEN_EXT = {'.comp', '.vert', '.frag', '.geom', '.pack', '.map', '.iso', '.xex', '.xiso', '.ppm', '.spv',
                 '.bin', '.so', '.a', '.o'}
BINARY_OK_EXT = {'.png', '.jpg', '.jpeg', '.gif', '.webp'}

problems = []
for base, dirs, files in os.walk(ROOT):
    dirs[:] = [d for d in dirs if d != '.git']
    for name in files:
        path = os.path.join(base, name)
        rel = os.path.relpath(path, ROOT).replace(os.sep, '/')
        ext = os.path.splitext(name)[1].lower()
        if ext in FORBIDDEN_EXT:
            problems.append('%s: a %s file (game-derived or binary)' % (rel, ext))
            continue
        if os.path.getsize(path) > 8 << 20:
            problems.append('%s: over 8 MB' % rel)
            continue
        if ext in BINARY_OK_EXT:
            continue
        data = open(path, 'rb').read()
        if b'\0' in data[:4096]:
            problems.append('%s: a binary file' % rel)
            continue
        text = data.decode('utf-8', 'replace')
        for number, line in enumerate(text.splitlines(), 1):
            for pattern, what in patterns:
                if pattern.search(line):
                    problems.append('%s:%d: %s' % (rel, number, what))
            for address in EMAIL.findall(line):
                if not EMAIL_OK.search(address):
                    problems.append('%s:%d: an e-mail address' % (rel, number))
for p in problems:
    print('publish gate: ' + p)
print('publish gate: %s' % ('FAILED' if problems else 'clean'))
sys.exit(1 if problems else 0)
