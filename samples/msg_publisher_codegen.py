#!/usr/bin/env python3
"""MsgPublisher<T, S> against Publisher, and handlers taking S::Id against SymbolId: compiles
samples/msg_publisher_codegen.cpp with the flags of a build at -O2 and -O3, and compares the instructions of each pair
of functions (nops of alignment left out). Prints one line per pair and level; exits 1 if a pair differs.

  python3 samples/msg_publisher_codegen.py out/cmake
"""
import json, os, re, shlex, subprocess, sys, tempfile

SOURCE = 'samples/msg_publisher_codegen.cpp'
PAIRS = [  # (a function with SymbolId, its twin with S::Id): parts of the demangled names
    ('viaPublisher(', 'viaMsgPublisher('),
    ('&Sink::bySymbolId', '&Sink::byId'),
    ('Dispatcher::subscribe<ZcTickMsg, native::engine::MainSymbol, FnSymbolId>',
     'Dispatcher::subscribe<ZcTickMsg, native::engine::MainSymbol, FnId>'),
    ('subscribeMsg<ZcTickMsg, native::engine::MainSymbol, FnSymbolId>',
     'subscribeMsg<ZcTickMsg, native::engine::MainSymbol, FnId>'),
]


def functions(obj):
    text = subprocess.run(['objdump', '-d', '-C', '--no-show-raw-insn', obj], check=True, capture_output=True,
                          text=True).stdout
    found, name = {}, None
    for line in text.splitlines():
        m = re.match(r'^[0-9a-f]+ <(.+)>:$', line.strip())
        if m:
            name = m.group(1)
            found[name] = []
        elif name and re.match(r'^\s*[0-9a-f]+:\s', line):
            ins = re.sub(r'\s+', ' ', re.sub(r'\s<.*$|#.*', '', line.split(':', 1)[1])).strip()  # no target names
            if ins and not ins.startswith(('nop', 'int3', 'data16')):
                found[name].append(re.sub(r'\b0x[0-9a-f]+\b', 'ADDR', ins) if ins.startswith(('j', 'call')) else ins)
    return found


def one(found, part):
    names = [n for n in found if part in n and ('lambda' in n or '(' in part)]
    names = [n for n in names if 'lambda' not in n or '__invoke' in n or 'operator()' not in n] or names
    if len(names) != 1:
        sys.exit(f'{part}: {len(names)} functions: {names}')
    return found[names[0]]


def main():
    build = sys.argv[1] if len(sys.argv) > 1 else 'out/cmake'
    entries = json.load(open(os.path.join(build, 'compile_commands.json')))
    entry = next(e for e in entries if e['file'].endswith(SOURCE))
    args = shlex.split(entry['command']) if 'command' in entry else entry['arguments']
    args = [a for a in args if not re.match(r'^-O\d?$|^-g$|^-flto', a)]
    out = args.index('-o')
    differ = False
    with tempfile.TemporaryDirectory() as tmp:
        for level in ('-O2', '-O3'):
            obj = os.path.join(tmp, 'codegen.o')
            cmd = args[:out] + [level, '-o', obj] + args[out + 2:]
            subprocess.run(cmd, check=True, cwd=entry['directory'])
            found = functions(obj)
            for a, b in PAIRS:
                fa, fb = one(found, a), one(found, b)
                same = fa == fb
                differ |= not same
                print(f'{level} {b}: {len(fa)} and {len(fb)} instructions, {"the same" if same else "DIFFERENT"}')
    sys.exit(1 if differ else 0)


main()
