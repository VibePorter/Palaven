# qrenderdoc.exe --python tools\win\rdc_postvs.py ; env RDC_IN, RDC_DIR, RDC_EIDS (';'-separated)
# For each event: post-VS outputs (position + every interpolant) of every indexed vertex, grouped by primitive.
import os, struct, traceback
import renderdoc as rd
folder = os.environ["RDC_DIR"]
out = open(os.path.join(folder, "postvs.txt"), "w")
def log(*a):
    out.write(" ".join(str(x) for x in a) + "\n"); out.flush()
try:
    rd.InitialiseReplay(rd.GlobalEnvironment(), [])
    cap = rd.OpenCaptureFile(); cap.OpenFile(os.environ["RDC_IN"], "", None)
    status, ctl = cap.OpenCapture(rd.ReplayOptions(), None)
    for eid in [int(x) for x in os.environ["RDC_EIDS"].split(";") if x]:
        ctl.SetFrameEvent(eid, True)
        st = ctl.GetPipelineState()
        refl = st.GetShaderReflection(rd.ShaderStage.Vertex)
        log("==== eid", eid, "outputs", [(s.varName, s.systemValue.name if hasattr(s.systemValue,'name') else s.systemValue, s.regIndex, s.compCount) for s in refl.outputSignature])
        post = ctl.GetPostVSData(0, 0, rd.MeshDataStage.VSOut)
        data = ctl.GetBufferData(post.vertexResourceId, post.vertexByteOffset, 0)
        log("numIndices", post.numIndices, "stride", post.vertexByteStride, "idxfmt", post.indexByteStride)
        idx = []
        if post.indexResourceId != rd.ResourceId.Null():
            ib = ctl.GetBufferData(post.indexResourceId, post.indexByteOffset, 0)
            f = {2: "<H", 4: "<I"}[post.indexByteStride]
            idx = [struct.unpack_from(f, ib, i * post.indexByteStride)[0] for i in range(post.numIndices)]
        else:
            idx = list(range(post.numIndices))
        nf = post.vertexByteStride // 4
        def vert(i):
            return struct.unpack_from("<%df" % nf, data, i * post.vertexByteStride)
        for p in range(len(idx) // 3):
            vs = [vert(idx[p * 3 + k]) for k in range(3)]
            log("prim", p, "idx", idx[p*3:p*3+3])
            for v in vs:
                log("   ", " ".join("%.5g" % x for x in v))
    ctl.Shutdown(); cap.Shutdown()
except Exception:
    log(traceback.format_exc())
out.close(); os._exit(0)
