# ME3 (2026-12-10): RenderDoc capture report, run inside qrenderdoc before its UI opens:
#   qrenderdoc.exe --python tools\me3\rd_report.py
# Reads RD_CAPTURES (';'-separated .rdc paths) and RD_OUT (output folder) from the environment. For each capture: every
# draw's pixel-shader textures and outputs, the min/max of each texture it reads (an empty plane reads 0..0), PNGs of
# the textures of draws that read 3 or more single-channel textures (Bink's Y / Cr / Cb), and PNGs of each render
# target after the last draw into it. Writes <out>/<capture>.txt, then exits without opening the UI.
import os
import sys
import traceback

import renderdoc as rd

OUT = os.environ.get('RD_OUT', r'C:\ME3_Recomp\work\rd')
CAPS = [c for c in os.environ.get('RD_CAPTURES', '').split(';') if c]
os.makedirs(OUT, exist_ok=True)


def walk(actions):
    for a in actions:
        yield a
        yield from walk(a.children)


def main():
    rd.InitialiseReplay(rd.GlobalEnvironment(), [])
    for path in CAPS:
        name = os.path.splitext(os.path.basename(path))[0]
        log = open(os.path.join(OUT, name + '.txt'), 'w', encoding='utf-8')
        try:
            report(path, name, log)
        except Exception:
            log.write(traceback.format_exc())
        log.close()
    rd.ShutdownReplay()


def report(path, name, log):
    cap = rd.OpenCaptureFile()
    if cap.OpenFile(path, '', None) != rd.ResultCode.Succeeded:
        log.write('cannot open\n')
        return
    status, ctl = cap.OpenCapture(rd.ReplayOptions(), None)
    if status != rd.ResultCode.Succeeded:
        log.write('cannot replay: %s\n' % status)
        return
    texs = {t.resourceId: t for t in ctl.GetTextures()}
    names = {}
    for r in ctl.GetResources():
        names[r.resourceId] = r.name

    def tdesc(rid):
        t = texs.get(rid)
        if t is None:
            return '%s (not a texture)' % rid
        return '%s %dx%d %s mips %d' % (names.get(rid, rid), t.width, t.height, t.format.Name(), t.mips)

    def minmax(rid):
        try:
            mn, mx = ctl.GetMinMax(rid, rd.Subresource(), rd.CompType.Typeless)
            return 'min (%.3f %.3f %.3f %.3f) max (%.3f %.3f %.3f %.3f)' % (
                mn.floatValue[0], mn.floatValue[1], mn.floatValue[2], mn.floatValue[3],
                mx.floatValue[0], mx.floatValue[1], mx.floatValue[2], mx.floatValue[3])
        except Exception as e:
            return 'minmax failed: %s' % e

    def save(rid, label):
        if rid not in texs:
            return
        ts = rd.TextureSave()
        ts.resourceId = rid
        ts.destType = rd.FileType.PNG
        ts.mip = 0
        ts.alpha = rd.AlphaMapping.Discard
        fn = os.path.join(OUT, '%s_%s.png' % (name, label))
        ctl.SaveTexture(ts, fn)
        log.write('    saved %s\n' % fn)

    draws = [a for a in walk(ctl.GetRootActions()) if a.flags & rd.ActionFlags.Drawcall]
    log.write('%s: %d draws\n' % (path, len(draws)))
    last_into = {}
    for i, a in enumerate(draws):
        ctl.SetFrameEvent(a.eventId, True)
        st = ctl.GetPipelineState()
        ps = st.GetShader(rd.ShaderStage.Pixel)
        used = []
        try:
            for u in st.GetReadOnlyResources(rd.ShaderStage.Pixel, True):
                rid = u.descriptor.resource
                if rid != rd.ResourceId.Null():
                    used.append((u.access.index, u.access.arrayElement, rid))
        except Exception as e:
            log.write('  ro failed %s\n' % e)
        outs = []
        try:
            for d in st.GetOutputTargets():
                if d.resource != rd.ResourceId.Null():
                    outs.append(d.resource)
        except Exception as e:
            log.write('  out failed %s\n' % e)
        for o in outs:
            last_into[o] = (i, a.eventId)
        single = [r for _, _, r in used if r in texs and texs[r].format.compCount == 1]
        movie = len(single) >= 3
        tail = i >= len(draws) - 12
        if movie or tail or i < 3:
            log.write('draw %d eid %d %s: %d idx/vtx, ps %s%s\n' % (i, a.eventId, a.GetName(ctl.GetStructuredFile()),
                                                                  a.numIndices, ps, '  <- 3+ single-channel textures' if movie else ''))
            for idx, el, rid in used:
                log.write('  tex [%d/%d] %s; %s\n' % (idx, el, tdesc(rid), minmax(rid)))
            for o in outs:
                log.write('  out %s\n' % tdesc(o))
            if movie:
                for k, rid in enumerate(single[:4]):
                    save(rid, 'eid%d_plane%d' % (a.eventId, k))
    log.write('\nrender targets after their last draw:\n')
    for rid, (i, eid) in sorted(last_into.items(), key=lambda kv: kv[1][0]):
        ctl.SetFrameEvent(eid, True)
        log.write('  draw %d eid %d -> %s; %s\n' % (i, eid, tdesc(rid), minmax(rid)))
        save(rid, 'eid%d_rt' % eid)
    # the swapchain image at the end of the frame
    ctl.SetFrameEvent(draws[-1].eventId if draws else 0, True)
    for t in texs.values():
        if t.creationFlags & rd.TextureCategory.SwapBuffer:
            log.write('swapchain %s; %s\n' % (tdesc(t.resourceId), minmax(t.resourceId)))
            save(t.resourceId, 'swapchain')
    ctl.Shutdown()
    cap.Shutdown()


try:
    main()
except Exception:
    with open(os.path.join(OUT, 'rd_report_error.txt'), 'w') as f:
        f.write(traceback.format_exc())
os._exit(0)
