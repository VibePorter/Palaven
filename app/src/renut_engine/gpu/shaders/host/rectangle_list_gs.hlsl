// Xenos rectangle lists: every three vertices are three corners of a screen
// rectangle and the GPU makes the fourth. The host draws them as triangle lists
// through this shader, which emits each rectangle as a two-triangle strip.
//
// The three corners do not come in a fixed order. N&B's D3D writes its own
// (ClearRects_D3D, 0x822043D8) as (left, top), (right, top), (right, bottom),
// the right angle at the second; N&B's full-screen passes draw (-1, 1),
// (1, 1), (-1, -1), the right angle at the first. So the shader finds the
// corner whose two edges are perpendicular, and the fourth corner is the one
// across the diagonal from it.
//
// The vertex layout is what XenosRecomp (RENUT_RECOMP) writes for every vertex
// shader and pixel shader: the position, then the 27 interpolators in this
// order, then the point sprite coordinate and size (see point_sprite_gs.hlsl).
// SPIR-V matches stages by location, which follows the order.

struct Vertex
{
    float4 position : SV_Position;
    float4 texcoord[16] : TEXCOORD0;
    float4 color[6] : COLOR0;  // COLOR0-5 (XenosRecomp INTERPOLATORS); with 2, POINTCOORD sat 4 locations early
    float4 normal[3] : NORMAL0;
    float4 tangent : TANGENT0;
    float4 binormal : BINORMAL0;
    float2 pointCoord : POINTCOORD;
    float pointSize : POINTSIZE;
};

// a + b - c for every output: the corner across the diagonal a-b from c.
Vertex Opposite(Vertex a, Vertex b, Vertex c)
{
    Vertex d;
    d.position = a.position + b.position - c.position;
    [unroll] for (uint i = 0; i < 16; ++i)
        d.texcoord[i] = a.texcoord[i] + b.texcoord[i] - c.texcoord[i];
    [unroll] for (uint j = 0; j < 6; ++j)
        d.color[j] = a.color[j] + b.color[j] - c.color[j];
    [unroll] for (uint k = 0; k < 3; ++k)
        d.normal[k] = a.normal[k] + b.normal[k] - c.normal[k];
    d.tangent = a.tangent + b.tangent - c.tangent;
    d.binormal = a.binormal + b.binormal - c.binormal;
    d.pointCoord = a.pointCoord + b.pointCoord - c.pointCoord;
    d.pointSize = a.pointSize + b.pointSize - c.pointSize;
    return d;
}

// ME3 (2026-12-12, ultimate base port 410, itc-nx's universal fix 01 "uam rectangle list GS registers"): the position
// is passed, not the whole vertex struct, for uam (deko3d's shader compiler). The same arithmetic.
float2 ScreenPosition(float4 pos)
{
    return pos.xy / pos.w;
}

// How far the corner at p is from a right angle: 0 when its edges to a and b
// are perpendicular; the other two corners of a rectangle are acute.
float Skew(float2 p, float2 a, float2 b)
{
    return abs(dot(a - p, b - p));
}

// ME3 (2026-12-12, ultimate base port 164, from fnxf_xiii's note of 2026-10-27): each corner by a constant index, one
// branch per right angle. input[corner] with a run-time index made SPIRV-Cross copy the three vertices into a local
// array of structs (fnxf_xiii: 52 KB of scratch a warp and 255 registers in uam's GS). The same vertices in the same
// order. The strip starts from the right angle c, then a and b, then the corner across the diagonal a-b.
void EmitRectangle(Vertex c, Vertex a, Vertex b, inout TriangleStream<Vertex> output)
{
    output.Append(c);
    output.Append(a);
    output.Append(b);
    output.Append(Opposite(a, b, c));
}

[maxvertexcount(4)]
void main(triangle Vertex input[3], inout TriangleStream<Vertex> output)
{
    const float2 p0 = ScreenPosition(input[0].position);
    const float2 p1 = ScreenPosition(input[1].position);
    const float2 p2 = ScreenPosition(input[2].position);
    const float s0 = Skew(p0, p1, p2);
    const float s1 = Skew(p1, p2, p0);
    const float s2 = Skew(p2, p0, p1);
    uint corner = 0;
    if (s1 < s0 && s1 <= s2)
        corner = 1;
    else if (s2 < s0 && s2 < s1)
        corner = 2;

    // Starting the strip from the right angle, in the given cyclic order,
    // keeps the winding of the three given vertices for both triangles.
    if (corner == 0)
        EmitRectangle(input[0], input[1], input[2], output);
    else if (corner == 1)
        EmitRectangle(input[1], input[2], input[0], output);
    else
        EmitRectangle(input[2], input[0], input[1], output);
}
