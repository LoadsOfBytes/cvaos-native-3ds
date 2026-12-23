#!/usr/bin/env python3
"""Prepare a copy of the decompilation sources for a modern compiler.

The decompilation (decomp/, a pinned git submodule) is never edited. This
script copies decomp/src and decomp/include into build/gen/ and changes
the copy:

  * drop register pins            register T x asm("rN")  -> register T x
  * drop empty asm barriers       asm("" ...);            -> (removed)
  * drop `static`                 where a header declares the name extern
  * function overrides            the definition of each function named in
                                  overrides.txt is removed; the port
                                  supplies its own
  * data left in the ROM          the files and tables of romdata.txt are
                                  removed; the linker gives them their GBA
                                  addresses
  * targeted replacements         the rules of replacements.txt
  * header appendices             platform/common/append/<path> is appended
                                  to build/gen/<path>

Inline asm that is left is listed in build/gen/report.txt. An override,
rule or appendix that finds nothing to apply to is an error (the
decompilation has changed).

Usage: prepare.py [--decomp DIR] [--out DIR]
"""
import argparse, fnmatch, os, re, shutil, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

RE_PIN = re.compile(r'(\bregister\b[^;=()]*?)\s*\basm\s*\(\s*"(?:r\d+|sb|sl|fp|ip|sp|lr)"\s*\)')
RE_COMMENT = re.compile(r'/\*.*?\*/|//[^\n]*', re.S)
RE_BARRIER = re.compile(r'\b(?:__)?asm(?:__)?\s*(?:(?:__)?volatile(?:__)?\s*)?\(\s*""(?:[^;"]|"[^"]*")*?\)\s*;')
RE_ASM_ANY = re.compile(r'\b(?:__)?asm(?:__)?\b')
# extern ... Name(...) asm("Other");  symbol aliases are valid for GCC/Clang on ELF
RE_ALIAS = re.compile(r'\)\s*asm\s*\(\s*"[A-Za-z_]\w*"\s*\)\s*;')


def read_overrides(path):
    """The entries of overrides.txt or romdata.txt."""
    names = []
    if os.path.exists(path):
        for line in open(path, encoding='utf-8'):
            line = line.split('#', 1)[0].strip()
            if line:
                names.append(line)
    return names


def remove_definition(text, name):
    """Replace the definition of function name (not calls or prototypes) by a
    comment, keeping the line numbers. Returns the text and the count."""
    pat = re.compile(r'^[A-Za-z_][^\n;{}()]*?\b' + re.escape(name) +
                     r'\s*\([^;{}]*\)\s*\{', re.M)
    n = 0
    while True:
        m = pat.search(text)
        if not m:
            return text, n
        depth, i = 1, m.end()
        while depth and i < len(text):
            depth += {'{': 1, '}': -1}.get(text[i], 0)
            i += 1
        lines = text.count('\n', m.start(), i)
        text = (text[:m.start()] + '/* %s: provided by platform/common */' % name +
                '\n' * lines + text[i:])
        n += 1


def remove_table(text, name):
    """Turn the definition of the table name into a declaration, keeping the
    line numbers. Returns the text and the count."""
    pat = re.compile(r'^((?:const\s+)?[A-Za-z_][\w \t*]*?\b' + re.escape(name) +
                     r'\s*(?:\[[^\]\n]*\])+)\s*=\s*\{[^;]*\};', re.M)
    return pat.subn(lambda m: 'extern %s;  /* in the ROM: romdata.txt */' % m.group(1) +
                    '\n' * m.group(0).count('\n'), text)


# the game's own declarations, e.g.
# extern void *memcpy(void *dst, const void *src, unsigned long size);
RE_LOCAL_LIBC = re.compile(r'^extern\s+void\s*\*\s*(?:memcpy|memset)\s*\([^;]*\)\s*;', re.M)


def transform(text, stats):
    """The transformations that need no list: pins, barriers, libc."""
    text, n = RE_PIN.subn(r'\1', text); stats['pins'] += n
    text, n = RE_BARRIER.subn('', text); stats['barriers'] += n
    text, n = RE_LOCAL_LIBC.subn('#include <string.h>', text); stats['libc'] += n
    return text


def unstatic_exported(out, stats):
    """agbcc accepts `extern T x;` (header) followed by `static T x = ...;`;
    modern compilers do not. Drop `static` from such definitions."""
    externs = set()
    for dirpath, _, files in os.walk(os.path.join(out, 'include')):
        for f in files:
            for m in re.finditer(r'^extern\s[^;(]*?\b([A-Za-z_]\w*)\s*(?:\[[^\]]*\]\s*)*;',
                                 open(os.path.join(dirpath, f), encoding='utf-8',
                                      errors='surrogateescape').read(), re.M):
                externs.add(m.group(1))
    pat = re.compile(r'^static\s+((?:const\s+)?[A-Za-z_]\w*\s+\**\s*([A-Za-z_]\w*)\s*[\[=;])', re.M)
    for dirpath, _, files in os.walk(os.path.join(out, 'src')):
        for f in files:
            if not f.endswith('.c'):
                continue
            p = os.path.join(dirpath, f)
            text = open(p, encoding='utf-8', errors='surrogateescape').read()
            n = sum(1 for m in pat.finditer(text) if m.group(2) in externs)
            if n:
                new = pat.sub(lambda m: m.group(1) if m.group(2) in externs else m.group(0), text)
                stats['unstatic'] += n
                open(p, 'w', encoding='utf-8', errors='surrogateescape').write(new)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--decomp', default=os.path.join(ROOT, 'decomp'))
    ap.add_argument('--out', default=os.path.join(ROOT, 'build', 'gen'))
    a = ap.parse_args()

    if os.path.exists(a.out):
        shutil.rmtree(a.out)
    stats = {'files': 0, 'pins': 0, 'barriers': 0, 'libc': 0, 'unstatic': 0, 'overrides': 0}
    remaining = []

    for sub in ('src', 'include'):
        for dirpath, _, files in os.walk(os.path.join(a.decomp, sub)):
            rel = os.path.relpath(dirpath, a.decomp)
            os.makedirs(os.path.join(a.out, rel), exist_ok=True)
            for f in files:
                if not f.endswith(('.c', '.h', '.inc')):
                    continue
                src = os.path.join(dirpath, f)
                text = open(src, encoding='utf-8', errors='surrogateescape').read()
                text = text.replace('\r\n', '\n')
                if f.endswith(('.c', '.h')):
                    text = transform(text, stats)
                open(os.path.join(a.out, rel, f), 'w', encoding='utf-8',
                     errors='surrogateescape').write(text)
                stats['files'] += 1

    unstatic_exported(a.out, stats)

    # function overrides
    names = read_overrides(os.path.join(ROOT, 'overrides.txt'))
    found = set()
    for dirpath, _, files in os.walk(os.path.join(a.out, 'src')):
        for f in files:
            if not f.endswith('.c'):
                continue
            p = os.path.join(dirpath, f)
            text = open(p, encoding='utf-8', errors='surrogateescape').read()
            changed = False
            for name in names:
                text, n = remove_definition(text, name)
                if n:
                    found.add(name); changed = True; stats['overrides'] += n
            if changed:
                open(p, 'w', encoding='utf-8', errors='surrogateescape').write(text)
    missing = [n for n in names if n not in found]

    # data left in the ROM
    entries = read_overrides(os.path.join(ROOT, 'romdata.txt'))
    found = set()
    for dirpath, _, files in os.walk(os.path.join(a.out, 'src')):
        for f in files:
            p = os.path.join(dirpath, f)
            rel = os.path.relpath(p, a.out).replace(os.sep, '/')
            text = new = open(p, encoding='utf-8', errors='surrogateescape').read()
            for entry in entries:
                if '/' in entry:
                    if fnmatch.fnmatch(rel, entry):
                        new = '/* in the ROM: romdata.txt */\n'
                        found.add(entry)
                elif f.endswith('.c'):
                    new, n = remove_table(new, entry)
                    if n:
                        found.add(entry)
            if new != text:
                open(p, 'w', encoding='utf-8', errors='surrogateescape').write(new)
    missing += [e for e in entries if e not in found]

    # targeted replacements: replacements.txt, lines "s|regex|replacement|"
    # (any delimiter after the leading s); each must apply at least once
    rep_missing = []
    rep_path = os.path.join(ROOT, 'replacements.txt')
    if os.path.exists(rep_path):
        rules = []
        for line in open(rep_path, encoding='utf-8'):
            line = line.rstrip('\n')
            if not line.strip() or line.lstrip().startswith('#'):
                continue
            d = line[1]
            _, pat, repl, _rest = line.split(d, 3)
            rules.append((line, re.compile(pat, re.M), repl.replace('\\' + d, d)))
        hits = dict.fromkeys([r[0] for r in rules], 0)
        for dirpath, _, files in os.walk(a.out):
            for f in files:
                if not f.endswith(('.c', '.h')):
                    continue
                p = os.path.join(dirpath, f)
                text = open(p, encoding='utf-8', errors='surrogateescape').read()
                new = text
                for key, rx, repl in rules:
                    new, n = rx.subn(repl, new)
                    hits[key] += n
                if new != text:
                    open(p, 'w', encoding='utf-8', errors='surrogateescape').write(new)
        stats['replacements'] = sum(hits.values())
        rep_missing = [k for k, v in hits.items() if v == 0]

    # header appendices: platform/common/append/<path> is appended to build/gen/<path>
    app = os.path.join(ROOT, 'platform', 'common', 'append')
    appended = 0
    for dirpath, _, files in os.walk(app):
        for f in files:
            rel = os.path.relpath(os.path.join(dirpath, f), app)
            dst = os.path.join(a.out, rel)
            if not os.path.exists(dst):
                rep_missing.append('append target missing: ' + rel)
                continue
            with open(dst, 'a', encoding='utf-8') as o:
                o.write('\n/* ---- appended: platform/common/append/%s ---- */\n' % rel)
                o.write(open(os.path.join(dirpath, f), encoding='utf-8').read())
            appended += 1

    # inline asm still left in the final generated copy
    for dirpath, _, files in os.walk(a.out):
        for f in sorted(files):
            if not f.endswith(('.c', '.h')):
                continue
            p = os.path.join(dirpath, f)
            text = open(p, encoding='utf-8', errors='surrogateescape').read()
            # blank out comments, keeping line numbers
            code = RE_COMMENT.sub(lambda m: re.sub(r'[^\n]', ' ', m.group(0)), text)
            for i, line in enumerate(code.split('\n'), 1):
                if RE_ASM_ANY.search(line) and not RE_ALIAS.search(line):
                    remaining.append('%s:%d: %s' % (os.path.relpath(p, a.out), i, line.strip()))

    with open(os.path.join(a.out, 'report.txt'), 'w', encoding='utf-8') as r:
        r.write('files %(files)d, pins removed %(pins)d, barriers removed %(barriers)d, '
                'local libc decls %(libc)d, static->extern %(unstatic)d, '
                'overrides removed %(overrides)d\n' % stats)
        r.write('header appendices %d, replacements %d\n' % (appended, stats.get('replacements', 0)))
        if missing:
            r.write('\noverrides or ROM data not found (renamed in decomp?):\n')
            r.writelines('  %s\n' % n for n in missing)
        if rep_missing:
            r.write('\nreplacements/appendices not applied (changed in decomp?):\n')
            r.writelines('  %s\n' % n for n in rep_missing)
        r.write('\nremaining inline asm (%d):\n' % len(remaining))
        r.writelines('  %s\n' % l for l in remaining)

    print('files %(files)d, pins %(pins)d, barriers %(barriers)d, libc %(libc)d, '
          'unstatic %(unstatic)d, overrides %(overrides)d' % stats)
    print('appendices %d, replacements %d, remaining asm %d, missing overrides %d'
          % (appended, stats.get('replacements', 0), len(remaining), len(missing)))
    if missing or rep_missing:
        print('not applied: ' + ', '.join(missing + rep_missing), file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
