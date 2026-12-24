#!/usr/bin/env python3
"""ME3 (2026-12-24): run this after adding or removing a hook (REX_HOOK*) when the code is not generated anew.

direct_calls.py --redo alone is not enough. flush_mode_flow.py removes checks of the number mode (denormals flushed or
kept) that follow from the code around them, and it takes a function without a hook for the game's own code. Once the
function is hooked those proofs are stale: the PC build repairs and logs them ("[enh] DIFFERENCE: flush-mode flow"), the
Switch build has no code there. On 2026-12-24 this left 234 stale checks from hooks added since 2026-12-19.

Same order as tools/post_codegen.py. Works on a copy, so that only files whose text changes are compiled again.
  python tools/me3/after_hook.py [--check]     --check: only say what would change
"""
import filecmp
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
GEN = os.path.join(ROOT, 'app', 'generated', 'default')


def main():
    names = [f for f in os.listdir(GEN) if re.search(r'\.(cpp|h)$', f)]
    with tempfile.TemporaryDirectory() as copy:
        for f in names:
            shutil.copy2(os.path.join(GEN, f), copy)
        for step in (['direct_calls.py', '--redo'], ['flush_hoist.py', '--restore'],
                     ['flush_mode_flow.py', '--redo', '--image', os.path.join(ROOT, 'out', 'default_image.bin')], ['flush_hoist.py']):
            done = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', step[0]), '--gen', copy, *step[1:]], capture_output=True, text=True)
            print((done.stdout.strip().splitlines() or [''])[-1][:200])
            if done.returncode:
                sys.exit('after_hook: %s failed, nothing changed\n%s' % (step[0], done.stderr))
        changed = [f for f in names if not filecmp.cmp(os.path.join(GEN, f), os.path.join(copy, f), shallow=False)]
        if '--check' not in sys.argv:
            for f in changed:
                shutil.copyfile(os.path.join(copy, f), os.path.join(GEN, f))
    print('after_hook: %d files %s' % (len(changed), 'would change' if '--check' in sys.argv else 'changed'))


if __name__ == '__main__':
    main()
