#!/usr/bin/env python3
"""me3-nx (2026-12-11): the ultimate base's test of ports 635-637, cut to what me3-nx took: 636 and port 612's macros in
the early-alpha tool (635's vskill pass and 637's tool names are not in me3-nx).
  - 636: tools/early_alpha.py refuses a componentwise call without arguments (Unsupported) instead of stopping.
  - 612: early_alpha.py reads renutXMul / renutXDot (shader_common.h) as a product and a dot, writes them back as the
    macros, and evaluates them in the Xenos rule (0 times anything is 0), a plain dot as before.
  python tools/tests/nier_tool_ports_test.py
"""
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import early_alpha as ea  # noqa: E402

failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print('FAIL:', what)


# 636
try:
    ea.width(('call', 'saturate', ()))
    check(False, 'an argumentless componentwise call is refused')
except ea.Unsupported:
    pass

# 612 in the early-alpha tool
n = ea.Parser('renutXMul(r0.x, r1.y) + renutXDot(r1.xyz, r2.xyz)').expr()
check(n[2][:2] == ('bin', '*z'), 'renutXMul parses as the Xenos product')
text = ea.emit(ea.comp(n, 0))
check(text == '(renutXMul(r0.x, r1.y) + renutXDot(float3(r1.x, r1.y, r1.z), float3(r2.x, r2.y, r2.z)))',
      'written back as the macros: ' + text)
plain = ea.emit(ea.comp(('call', 'dot', (('var', 'r1'), ('var', 'r2'))), 0))
check(plain.startswith('dot(float4('), 'a plain dot stays a dot: ' + plain)
scalar = ea.emit(ea.comp(ea.Parser('renutXDot(r0.x, r1.x)').expr(), 0))
check(scalar == 'renutXMul(r0.x, r1.x)', 'a one-component Xenos dot is the Xenos product: ' + scalar)


def ev(node, values):
    run = ea.Run.__new__(ea.Run)
    run.values = values
    run.bools = {}
    return run.ev(node)


# The evaluator (the tool's self check): the Xenos product and dot give 0 for 0 * inf, the plain product NaN.
check(ev(('bin', '*z', ('num', '0.0'), ('num', 'inf')), {}) == 0.0, 'the evaluator: 0 *z inf = 0')
plain_nan = ev(('bin', '*', ('num', '0.0'), ('num', 'inf')), {})
check(plain_nan != plain_nan, 'the evaluator: 0 * inf = NaN for a plain product')
check(ev(('dot', (('num', '0.0'), ('num', '2.0')), (('num', 'inf'), ('num', '3.0')), 'z'), {}) == 6.0,
      'the evaluator: a Xenos dot zeroes 0 * inf')

print('nier_tool_ports_test:', 'PASS' if not failures else f'{failures} FAILED')
sys.exit(1 if failures else 0)
