"""Reads the logs of saves.ps1 (2026-12-24): python tools/me3/smoke/saves_report.py <results.txt>...
For every run: did it end by itself, frame rates, draws; every check with how much it compared and what it found; crash, hang and
error lines that no other run has. Says 'NOTHING COMPARED' for a check that never saw anything, so that a 0 is not taken for a pass."""
import re, sys, collections
CHECKS = [  # name, pattern with the groups (compared, wrong)
    ('exports', r'\[loading\] exports: (\d+) searches.*?indexes, (\d+) different'), ('native functions', r'native functions: (\d+) searches.*?names, (\d+) different'),
    ('actor ticks', r'\[actor-ticks\] a frame.*?; (\d+) compared, (\d+) different'), ('actor updates', r'\[actor-updates\] a frame.*?check: (\d+) compared, (\d+) different'),
    ('particle vertices', r'\[particle-verts\] [^:]+: \d+ draws, (\d+) particles, (\d+) different'), ('animations', r'\[pose-native\].*?; compared (\d+) animations, (\d+) different'),
    ('script', r'\[me3-script\] check:.*?; (\d+) expressions compared, (\d+) different'), ('sound', r'\[me3-sound\] check [^:]+: (\d+) calls.*?, (\d+) DIFFERENT'),
    ('textures', r'\[texture-update\] ours: \d+ updates, (\d+) textures.*?check: (\d+) different'), ('read-ahead', r'\[io\] readahead: (\d+) reads.*?, (\d+) verify mismatches'),
    ('static prepass', r'\[static-prepass\] check: (\d+) draws compared, (\d+) with'), ('static base', r'\[static-base\] check.*?: (\d+) draws compared, (\d+) with'),
    ('static light', r'\[static-light\] check.*?: (\d+) draws compared, (\d+) with'), ('static helper', r'\[static-helper\] check: (\d+) lists the same \(\d+ draws\); (\d+) lists'),
    ('object table', r'\[object-table\] check since the start: (\d+) objects done twice, (\d+) differences'), ('setters', r'(?:rasterizer|stream|index buffer) \d+ calls, (\d+) native, \d+ unchanged, (\d+) WRONG'),
    ('mesh parameters', r'(?:VS|PS|SetMesh) [0-9A-F]{8}: \d+ native(?:, \d+ [a-z ]+)*, (\d+) compared, (\d+) WRONG'), ('material', r'\[me3-material\].*?, (\d+) compared, (\d+) WRONG'),
    ('occlusion boxes', r'\[me3-umbra-boxes\] check: (\d+) commands, (\d+) with other'), ('generated code', r'generated-code self-checks so far: (\d+).*?; (\d+) differenc'),
    ('number mode', r'flush-mode flow: (\d+) checks.*?, (\d+) had to switch'), ('prepass groups', r'\[prepass-batch\].*?check: (\d+) compared, (\d+) wrong'),
    ('base groups', r'\[base-batch\].*?check: (\d+) compared, (\d+) wrong'), ('light lists', r'\[light-walk\].*?; (\d+) nodes compared, (\d+) '),
    ('pose buffers', r'\[pose-buffers\].*?; (\d+) compared, (\d+) different'), ('particle copies', r'live copy check: (\d+) emitters()'),
    ('texture cards', r'; (\d+) of the checks without reading.*?, (\d+) of those wrong'),
    ('page checks', r'\[card-blocks\] (\d+) checks.*?; missed (\d+)'), ('particle checks', r'(\d+)\.\d levels remembered or read, [\d.]+ read, (\d+) different answers'),
    ('store cards', r'store cards: (\d+) copies()')]
SINCE_START = {'exports', 'native functions', 'read-ahead', 'object table', 'generated code', 'number mode', 'script', 'sound', 'texture cards', 'page checks'}
BAD = re.compile(r'DIFFEREN|MISMATCH|WRONG: |\] DIFFERENT|exception|crash|access violation|FATAL|fatal|\[critical\]|device lost|\[freeze|deadlock|stuck|timed out waiting|turned? off for|for the rest of|\[error\]', re.I)
IGNORE = re.compile(r'sa2-nx build|proven by sampled lines|device not found|TOC_|0 different|0 DIFFERENT|0 differenc|0 WRONG|no difference|0 verify mismatch|not ready timed out 0|0 mismatch')
norm = lambda s: re.sub(r'[0-9A-F]{6,}|0x[0-9a-fA-F]+|\d+(\.\d+)?', '#', s[s.find('] [t') + 1:])
runs = [l.strip().split('|') for f in sys.argv[1:] for l in open(f, encoding='utf-8-sig') if '|' in l]
for name, mode, path, how, mb in runs:
    text = open(path + '/runtime.log', encoding='utf-8', errors='replace').read(); lines = text.split('\n')
    fps = [(float(a), int(b) // 300) for a, b in re.findall(r'\((\d+\.\d+) fps\).*?; (\d+) draws', text)]
    hit = sorted((float(x) for x in re.findall(r'\[hitch\] frame \d+: (\d+\.\d+) ms', text)), reverse=True)
    print(f'##### {name} {mode}: {how}, {mb} MB, {len(lines)} lines; draws a frame after 60 s {[d for _, d in fps[6:]]}, fps {[f for f, _ in fps[6:]]}; longest frames {hit[:4]}')
    new = re.findall(r"\[save\] create '([^']+)'", text)
    if new: print(f'   ! NOT THE SAVE: the game started a new career, {new[0]}')
    out = []
    for check, pat in CHECKS:
        m = [(int(a), int(b or 0)) for a, b in re.findall(pat, text)]
        if not m: continue
        a, b = (max(x[0] for x in m), max(x[1] for x in m)) if check in SINCE_START else (sum(x[0] for x in m), sum(x[1] for x in m))
        out.append(f'{check}: {a:,} / {b}' + (' <<<<' if b else '') + ('' if a else ' NOTHING COMPARED'))
    print('   ' + '; '.join(out))
    seen = collections.OrderedDict()
    for l in lines:
        if BAD.search(l) and not IGNORE.search(l): seen.setdefault(norm(l)[:90], [0, l])[0] += 1
    for n, l in list(seen.values())[:14]: print(f'   ! {n} x {l[12:330]}')
