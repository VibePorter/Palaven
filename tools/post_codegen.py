#!/usr/bin/env python3
"""The post-codegen steps of the codegen flavour, in one place (docs/enhancements.md, "Build-time").

Run after EVERY codegen, by tools/codegen.ps1 and by the build itself: app/CMakeLists.txt appends this script to the
generated sa2_codegen command, because the PC build re-runs the generator on its own whenever an input changes (the
manifest, a toml, the xex, the generator binary) and that would otherwise drop the steps silently.

  - the flavour is read from app/codegen_flavor.toml (written by tools/codegen.ps1 -Flavor): "optimised" when it sets
    any codegen key, else "classic". An explicit `# codegen-stage:` marker instead selects a validated,
    generator-only partial experiment: none of the optimised post-codegen passes below run;
  - optimised: tools/pch_no_volatile.py + tools/loop_barriers.py (required together) and tools/direct_calls.py on both
    generated trees; then sasrt-nx's steps of 2026-10-12, each a rename of calls into macros the generated pch
    defines: tools/guest_cas.py (compare-and-swap without the legacy builtin's trailing `dmb ish` on AArch64),
    tools/flush_mode_flow.py (the flush-mode checks the control flow and the callees' summaries fix: nothing on the
    Switch, still tested in the PC build), tools/vec_byteswap.py (the 16-byte reversal of guest vector loads and
    stores without a table lookup on AArch64) and tools/pch_neon_shuffles.py (constant word shuffles as one
    permutation on AArch64);
  - optimised, the second CPU round of 2026-10-12 (each step has its own compile-time switch back, see the tool):
      tools/indirect_calls.py   every `bctrl` tagged with its site (PC census), and the sites of
                                app/indirect_promotions.txt as a guarded direct call. Before direct_calls.py.
      tools/ro_constants.py     loads from the image's read-only data as constants. Before float_loads.py.
      tools/float_loads.py      a single-precision load straight into a float register
      tools/frame_traffic.py    the link register and the non-volatile saves of the function prologues
      tools/leaf_locals.py      the ctx registers of leaf functions with loops as locals. Last: it renames registers.
      tools/pch_cold_traps.py   the pch's trap helper (before every division) out of line and cold
  - optimised, the third CPU round of 2026-10-12:
      tools/loop_locals.py      the ctx registers a call-free loop uses as locals for the length of the loop (the
                                barrier stays). After loop_barriers.py, before the localized copies and
                                leaf_locals.py (which takes the leaf functions).
    ro_constants.py and the entry modes of flush_mode_flow.py need the generator's image dump (out/default_image.bin,
    written by tools/codegen.ps1 through REXGLUE_DUMP_IMAGE); the steps whose PC form calls into the app
    (indirect_calls, ro_constants) run on the game's tree only, not on the stage module (a DLL of its own on the PC);
  - both: the localized native copies (tools/localize_native.py --list app/src/cpu/hot/localized.txt) and
    app/generated/codegen_flavor.txt (the build's name in the first "[enh]" log line).

Every step is idempotent and the whole sequence is too: a second run of this script on a processed tree changes no
file (checked on a copy: tools/scratch_ab.py copy, then this script twice with --gen out/gen_scratch and a hash of the
tree after each run; the profile of a PGO build fits only the exact
text it was made from).

  python tools/post_codegen.py [--gen <generated folder>]
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, 'app')
GEN = os.path.join(APP, 'generated')
IMAGE = os.path.join(ROOT, 'out', 'default_image.bin')
PROMOTIONS = os.path.join(APP, 'indirect_promotions.me2.txt' if os.environ.get('PORT_GAME', 'me3') == 'me2' else 'indirect_promotions.txt')
# ME3 (2026-12-10): which game the tree is built for (as in the Dunwall tree). The ME2-only passes below patch ME2's
# addresses; ME2's lists are kept as *.me2.* files. Default me3.
GAME = os.environ.get('PORT_GAME', 'me3')


def run(*args):
    result = subprocess.run([sys.executable, *args], cwd=ROOT)
    if result.returncode != 0:
        sys.exit(f'post_codegen: {" ".join(os.path.basename(a) for a in args[:1])} failed ({result.returncode})')


def tool(name):
    return os.path.join(ROOT, 'tools', name)


def select_pipeline(flavor_toml):
    """Partial experiments must never implicitly enable all post-codegen passes."""
    enabled = set(re.findall(r'^\s*([a-z_]+)\s*=\s*true\s*(?:#.*)?$', flavor_toml, re.M))
    stage = re.search(r'^# codegen-stage: ([a-z0-9-]+)\s*$', flavor_toml, re.M)
    if stage:
        expected = {
            's1-fp-moves': {'fp_moves_modeless'},
            's2-control-locals': {'fp_moves_modeless', 'cr_as_local', 'ctr_as_local',
                                  'xer_as_local', 'reserved_as_local'},
        }
        name = stage.group(1)
        if name not in expected or enabled != expected[name]:
            raise ValueError(f'invalid generator-only stage {name}: {sorted(enabled)}')
        return name, False
    return ('optimised', True) if enabled else ('classic', False)


def main():
    gen = sys.argv[sys.argv.index('--gen') + 1] if '--gen' in sys.argv else GEN
    scratch = gen != GEN  # a copy for measurements (tools/scratch_ab.py): no localized copies, no flavour file
    flavor_toml = open(os.path.join(APP, 'codegen_flavor.toml'), encoding='utf-8').read()
    flavor, optimised = select_pipeline(flavor_toml)
    if GAME == 'me3':
        run(tool('me3/stack_vectors.py'), '--gen', os.path.join(gen, 'default'), '--restore')
    # me2-nx-deko: no tools/mgr_repair_branches.py (MGR's jump tables, MGR's addresses).
    trees = [t for t in ('default', 'data_dll') if os.path.isdir(os.path.join(gen, t))]
    if optimised:
        if not os.path.isfile(IMAGE):
            sys.exit('post_codegen: out/default_image.bin is missing (the image dump of the code generator): run '
                     'tools\\codegen.ps1 -Flavor optimised once, it writes it (REXGLUE_DUMP_IMAGE)')
        xex = os.path.join(ROOT, 'assets', 'game_root', 'default.xex')
        if os.path.isfile(xex) and os.path.getmtime(xex) > os.path.getmtime(IMAGE):
            sys.exit('post_codegen: out/default_image.bin is older than assets/game_root/default.xex: run '
                     'tools\\codegen.ps1 -Flavor optimised (it writes the dump again)')
        run(tool('pch_no_volatile.py'), *[os.path.join(gen, t, 'sa2_pch.h') for t in trees])
        os.environ.setdefault('REXSDK_DIR', os.path.join(ROOT, 'sdk'))
        # Second round: the tagged and promoted indirect calls. Before direct_calls.py (a promoted call is a direct
        # call like any other: __imp__ where its target has no hook) and BEFORE loop_barriers.py: a loop needs no
        # barrier when every way round it passes an indirect call, and a promoted call is no longer one (the
        # compiler can inline its target and see that it leaves the polled memory alone).
        run(tool('indirect_calls.py'), '--gen', os.path.join(gen, 'default'), '--promote', PROMOTIONS)
        # REQUIRED with pch_no_volatile.py: without barriers GCC turns guest polling loops into infinite loops.
        run(tool('loop_barriers.py'), *[os.path.join(gen, t) for t in trees])
        run(tool('pch_cold_traps.py'), *[os.path.join(gen, t, 'sa2_pch.h') for t in trees])
        for tree in trees:
            # Undo and redo in one pass: a function hooked since the last run (a new native) must be called through
            # its hook again. --redo writes only the files that change, so the build does not recompile the others.
            run(tool('direct_calls.py'), '--redo', '--gen', os.path.join(gen, tree))
        for tree in trees:
            # ME3 (2026-12-14): the hoisted loop-header flush checks out first (put back below, after single_floats),
            # so flush_mode_flow.py --redo reads the original checks when this script runs again on a tree.
            run(tool('flush_hoist.py'), '--gen', os.path.join(gen, tree), '--restore')
        for tree in trees:
            # sasrt-nx's steps (2026-10-12). After direct_calls.py: the flush-mode proofs depend on which callees are
            # called directly, and --redo drops proofs from before a function was hooked. They only rename calls to
            # macros of the generated pch, so the localized copies below are made from the same statements.
            run(tool('guest_cas.py'), '--gen', os.path.join(gen, tree))
            # The entry modes (second round) need the image: the game's tree only.
            run(tool('flush_mode_flow.py'), '--redo', '--gen', os.path.join(gen, tree),
                *(['--image', IMAGE] if tree == 'default' else []))
            run(tool('vec_byteswap.py'), '--gen', os.path.join(gen, tree))
            run(tool('pch_neon_shuffles.py'), os.path.join(gen, tree, 'sa2_pch.h'))
        # Second round, the rest. ro_constants before float_loads (it folds the integer form of a float load).
        # ME3 (2026-12-13, ultimate rows 412 / 485): --xex = the manifest's executable, so loads of the XEX's import
        # records (kernel-variable addresses the loader writes at run time) stay loads; without it 95 such loads were
        # folded to the generator process's addresses (work/ultimate_codegen_cpu_audit_1213.md item 9).
        xex = os.path.normpath(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'assets', 'game_root', 'default.xex'))
        run(tool('ro_constants.py'), '--gen', os.path.join(gen, 'default'), '--image', IMAGE,
            *(['--xex', xex] if os.path.isfile(xex) else []))
        for tree in trees:
            run(tool('float_loads.py'), '--gen', os.path.join(gen, tree))
            run(tool('frame_traffic.py'), '--gen', os.path.join(gen, tree))
    if optimised:
        for tree in trees:
            # Third round: the ctx registers of call-free loops as locals for the length of the loop. Before the
            # localized copies, which are made from this text and rename its ctx registers once more.
            run(tool('loop_locals.py'), '--gen', os.path.join(gen, tree))
    if not scratch:
        # Before leaf_locals.py in a fresh tree; after it when this script runs again (the tool reads both forms).
        run(tool('localize_native.py'), '--list', os.path.join(APP, 'src', 'cpu', 'hot',
                                                            'localized.me2.txt' if GAME == 'me2' else 'localized.txt'))
    if optimised:
        for tree in trees:
            run(tool('leaf_locals.py'), '--gen', os.path.join(gen, tree))
        # ME2 (2026-11-02, from naruto-nx's post_codegen.sh = banjo-nx / sasrt-nx tools): guest fneg / fabs / fnabs as
        # float operations instead of integer bit flips through a GPR, and fadds / fsubs / fmuls / fdivs / fsqrts /
        # frsp of proven single inputs computed in float (bit-identical: double rounding is innocuous for these),
        # which lets GCC keep chains in single registers without fcvt pairs. After leaf_locals.py (they read its
        # local names too); idempotent. Off at compile time: REX_FP_SIGN_INTEGER / REX_SINGLE_FLOATS_OFF
        # (CMake ME2_GEN_FLOAT_FORMS=OFF). fp_sign_ops is exact only while the game never rounds up / down: the SDK
        # logs "[fpscr] guest selected directed rounding" if it ever does.
        for tree in trees:
            run(tool('fp_sign_ops.py'), '--gen', os.path.join(gen, tree))
            run(tool('single_floats.py'), '--gen', os.path.join(gen, tree))
        if GAME == 'me3':
            # ME3 (2026-12-14, ultimate row 200; work/ultimate_codegen_cpu_audit_1213.md item 5): calls of the CRT
            # memcpy (sub_8332DD70: std r3,-8(r1) first, every return ld r3,-8(r1)) and memset (sub_8332E3D0: r3
            # untouched) with a constant size of 1-64 bytes inline (sdk/include/rex/ppc/memcalls.h, tested by
            # sdk/tests/memcalls_test.cpp); the original call where the copy would smear (overlap), cover the r1-8
            # slot or touch the physical views (GPU data, carded by the original's stores). Before the store cards.
            # Switch back: CMake ME3_GEN_INLINE_MEMCALLS=OFF (REX_INLINE_MEMCALLS_OFF).
            run(tool('inline_memcalls.py'), '--gen', os.path.join(gen, 'default'),
                '--memcpy', '8332DD70', '--memset', '8332E3D0')
        for tree in trees:
            # ME3 (2026-12-14, cpu_aggressive A; audit item 8): a loop header's flush-mode check in front of the loop.
            # It used to be skipped "because the Switch has a fixed flush mode": no longer true since
            # REX_PPC_FIXED_FLUSH = 0 (the Umbra title fix). Exact under the dynamic mode too (its header). Switch
            # back: CMake ME3_GEN_FLUSH_HOIST=OFF (REX_FLUSH_HOIST_OFF).
            run(tool('flush_hoist.py'), '--gen', os.path.join(gen, tree))
    # New ME2 hooks must also intercept direct calls left by earlier generator
    # passes, in both classic and optimised trees.
    if GAME == 'me2':
        run(tool('me2_option_hooks.py'), '--gen', os.path.join(gen, 'default'))
        run(tool('me2_ui_input_hooks.py'), '--gen', os.path.join(gen, 'default'))
        # ME2 (2026-10-26): size-aware draw distance of small static meshes in InitViews' element loop. Last: it
        # reads the register names the steps above gave (ll_f0, ll_r11), in both flavours.
        run(tool('pch_cull_distance.py'), '--gen', os.path.join(gen, 'default'))
    # ME2 (2026-10-27): plain dcbz clears the whole 128-byte line on the Xbox 360 (ReXGlue: 32 bytes).
    for tree in trees:
        run(tool('dcbz_128.py'), '--gen', os.path.join(gen, tree))
    # ME2 (2026-10-28, from mk9-nx / sa2-nx / banjo-nx): the store cards, last: every guest store outside the stack
    # marks its 4 KB page, so Renut proves its cached vertex, index and texture copies without hashing them
    # (banjo_renut_store_cards). Idempotent; REX_STORE_CARDS_OFF compiles the cards out. No branch is added (a byte
    # store per guest store), so the functions' control flow, and the PGO profile made on it, stay as they were.
    run(tool('store_cards.py'), '--gen', os.path.join(gen, 'default'), '--hot', '-')
    # ME2 (2026-11-04): the watch marks, after the cards: the card stores of the functions that write the D3D device
    # also mark its 64-byte chunk, so Renut's draw capture compares only those (me2_renut_watch_chunks). Branch-free.
    watch_list = os.path.join(APP, 'watch_writers.me2.txt' if GAME == 'me2' else 'watch_writers.txt')
    if os.path.exists(watch_list):
        run(tool('watch_marks.py'), '--gen', os.path.join(gen, 'default'), '--list', watch_list,
            *(['--me3'] if GAME == 'me3' else []))
    if GAME == 'me3' and optimised:
        run(tool('me3/hotloops.py'), '--gen', os.path.join(gen, 'default'))
        # ME3 (2026-12-14, ultimate base idea 207): the interlocked loops as one pair of exclusives, behind the run-time
        # switch me3_interlocked (A/B 193). After store_cards.py (REX_GUEST_CAS_C's card goes into the new form) and
        # watch_marks.py (REX_GUEST_CAS_W is left as it is). Takes itself out first, so a rerun is idempotent.
        run(tool('interlocked.py'), '--gen', os.path.join(gen, 'default'))
        run(tool('me3/copy_loops.py'), '--gen', os.path.join(gen, 'default'))
        run(tool('me3/byte_loops.py'), '--gen', os.path.join(gen, 'default'))
        run(tool('me3/stack_vectors.py'), '--gen', os.path.join(gen, 'default'))
        run(tool('me3/sound_scalar.py'), '--gen', os.path.join(gen, 'default'))
        run(tool('me3/split_particle_tick.py'), '--gen', os.path.join(gen, 'default'))
    if GAME == 'me3':
        run(tool('me3/native_tables.py'), '--gen', os.path.join(gen, 'default'))
    if scratch:
        print(f'post_codegen: {flavor} codegen steps done on {gen}')
        return
    # Round 7: the options added since round 6 are named too, so a console log tells the builds apart.
    extras = [name for key, name in (('non_volatile_as_local', 'non-volatile locals'), ('elide_lr_stores', 'no lr stores'),
                                     ('fp_moves_modeless', 'modeless fp moves'),
                                     ('non_argument_as_local', 'non-argument locals'),
                                     ('fp_mode_lookahead', 'fp mode lookahead'),
                                     ('fcti_inline', 'second round'))
              if re.search(r'^\s*' + key + r'\s*=\s*true', flavor_toml, re.M)]
    # Written only when it changes: the file is a CMake configure dependency (app/CMakeLists.txt), and rewriting it
    # made every build re-run CMake, rebuild the generator and run the codegen again (2026-10-07).
    text = f'{flavor} codegen' + (f' ({", ".join(extras)})' if extras else '')
    path = os.path.join(GEN, 'codegen_flavor.txt')
    try:
        old_text = open(path, encoding='utf-8').read()
    except OSError:
        old_text = None
    if old_text != text:
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(text)
    print(f'post_codegen: {flavor} codegen steps done')


if __name__ == '__main__':
    main()
