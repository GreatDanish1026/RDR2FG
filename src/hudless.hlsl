// HUD-less frame for DLSS Frame Generation: the game's final encode (ps8405e2ef, docs/FINDINGS.md)
// applied to our copy of its HUD target taken before the HUD is drawn, without the game's optional
// 3D LUT (the add-on skips HUD-less frames when the LUT is on) and blue-noise dither.
// Compiled by build.ps1 with fxc into hudless_cs.h.

cbuffer Encode : register(b0) {
    uint4 flags;  // x: 1 = the input is linear already (no decode)
    float4 c0;    // the game's CB1[18][0]: x = nits scale
    float4 c2;    // CB1[18][2]: w = linear-segment divisor of the decode
    float4 c3;    // CB1[18][3]: x = exponent, y/z = curve, w = PQ normalization (10000)
};

Texture2D<float4> Src : register(t0);
RWTexture2D<unorm float4> Dst : register(u0);

float3 Pq(float3 v) {
    const float3 p = pow(abs(v), 0.159302);
    return pow((0.835938 + 18.851562 * p) / (1.0 + 18.6875 * p), 78.84375);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    Dst.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float3 c = Src[id.xy].rgb;
    if (flags.x == 0) {
        const float3 lin = c / c2.w;
        const float3 curve = exp2(log2((c + c3.z) / c3.y) * (1.0 / c3.x));
        c = (c < 0.003131 / c2.w) ? lin : curve;
    }
    float3 r;
    r.x = dot(float3(0.627404, 0.329282, 0.043314), c);
    r.y = dot(float3(0.069097, 0.919540, 0.011361), c);
    r.z = dot(float3(0.016392, 0.088013, 0.895595), c);
    r = r * c0.x / c3.w;
    Dst[id.xy] = float4(Pq(r), 1.0);
}
