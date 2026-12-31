// Final pass: game image (gamma 2.2, 1.0 = SDR white, HDR highlights above) -> scRGB.
Texture2D<float4> src : register(t0);
Texture1D<float4> ramp : register(t1); // optional gamma ramp set by the game (options menu brightness)
SamplerState lin : register(s0);
cbuffer C : register(b0) { float paperWhite; float peak; float shoulder; float useRamp; };

void vs(uint id : SV_VertexID, out float4 pos : SV_Position)
{
    float2 uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

static const float3x3 to2020 = { 0.627404, 0.329283, 0.043313,  0.069097, 0.919540, 0.011362,  0.016391, 0.088013, 0.895595 };
static const float3x3 to709  = { 1.660491, -0.587641, -0.072850,  -0.124550, 1.132900, -0.008349,  -0.018151, -0.100579, 1.118730 };

float3 applyRamp(float3 c)
{
    // inside 0..1: exactly the ramp; above: carry on with the ramp's value at white
    float3 s = saturate(c) * (255.0 / 256.0) + 0.5 / 256.0;
    float3 r = float3(ramp.SampleLevel(lin, s.r, 0).r, ramp.SampleLevel(lin, s.g, 0).g, ramp.SampleLevel(lin, s.b, 0).b);
    return r * max(c, 1.0);
}

float4 ps(float4 pos : SV_Position) : SV_Target
{
    float3 c = src.Load(int3(pos.xy, 0)).rgb;
    c = min(max(c, 0.0), 100.0); // also turns NaN into 0
    if (useRamp > 0.5) c = applyRamp(c);
    if (peak <= 0) return float4(saturate(c), 1.0); // SDR output
    if (shoulder <= 0) return float4(pow(saturate(c), 2.2) * paperWhite / 80.0, 1.0); // toggled off: clipped like the original
    c = pow(c, 2.2) * paperWhite;         // nits
    // Peak roll-off on the brightest BT.2020 channel (keeps hue); untouched below the shoulder.
    float3 w = max(mul(to2020, c), 0.0);
    float m = max(w.r, max(w.g, w.b));
    float s = max(peak * shoulder, min(paperWhite, peak * 0.9));
    if (m > s) { float r = peak - s; w *= (s + r * (1.0 - exp(-(m - s) / r))) / m; }
    return float4(mul(to709, w) / 80.0, 1.0);
}
