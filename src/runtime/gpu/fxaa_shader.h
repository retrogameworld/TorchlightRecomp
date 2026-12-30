// FXAA for Torchlight Recompiled (Step 7) - our own HLSL implementation of the FXAA 3.11 "quality"
// algorithm described by Timothy Lottes (NVIDIA, 2011): local luma contrast test, horizontal/vertical
// edge choice, search along the edge with the quality preset step sizes, then a sub-pixel blend.
//   antialiasing = "fxaa"         -> quality preset 12 (5 search steps), edge threshold 0.166 / min 0.0833
//   antialiasing = "fxaa_extreme" -> quality preset 39 (12 search steps), edge threshold 0.063 / min 0.0312
// Compiled at startup with DXC to SPIR-V (VERTEX / PIXEL and FXAA_EXTREME are defined by the caller).
#pragma once
static const char* g_fxaaShaderSource = R"FXAA(
struct PushConstants { uint TextureIndex; uint SamplerIndex; float2 RcpFrame; float2 UvScale; float2 UvOffset; };
[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;
Texture2D<float4> g_Textures[] : register(t0, space0);
SamplerState g_Samplers[] : register(s0, space3);
struct Interpolators { float4 Position : SV_Position; float2 Uv : TEXCOORD0; };
#ifdef VERTEX
Interpolators main(uint vertexId : SV_VertexID)
{
    Interpolators o;
    float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    o.Position = float4(uv * 2.0 - 1.0, 0.0, 1.0);
    o.Uv = uv * g_PushConstants.UvScale + g_PushConstants.UvOffset;
    return o;
}
#else
#ifdef FXAA_EXTREME
static const int STEPS = 12;
static const float STEP_SIZE[12] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0 };
static const float EDGE_THRESHOLD = 0.063;
static const float EDGE_THRESHOLD_MIN = 0.0312;
static const float SUBPIX = 0.75;
#else
static const int STEPS = 5;
static const float STEP_SIZE[5] = { 1.0, 1.5, 2.0, 4.0, 12.0 };
static const float EDGE_THRESHOLD = 0.166;
static const float EDGE_THRESHOLD_MIN = 0.0833;
static const float SUBPIX = 0.75;
#endif
float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float4 Tap(float2 p) { return g_Textures[g_PushConstants.TextureIndex].SampleLevel(g_Samplers[g_PushConstants.SamplerIndex], p, 0); }
float LumaAt(float2 p) { return Luma(Tap(p).rgb); }
float4 main(Interpolators i) : SV_Target0
{
    const float2 rcp = g_PushConstants.RcpFrame;
    float2 pos = i.Uv;
    float4 center = Tap(pos);
    float lumaM = Luma(center.rgb);
    float lumaS = LumaAt(pos + float2(0, 1) * rcp);
    float lumaE = LumaAt(pos + float2(1, 0) * rcp);
    float lumaN = LumaAt(pos + float2(0, -1) * rcp);
    float lumaW = LumaAt(pos + float2(-1, 0) * rcp);

    float rangeMax = max(max(lumaN, lumaW), max(lumaE, max(lumaS, lumaM)));
    float rangeMin = min(min(lumaN, lumaW), min(lumaE, min(lumaS, lumaM)));
    float range = rangeMax - rangeMin;
    if (range < max(EDGE_THRESHOLD_MIN, rangeMax * EDGE_THRESHOLD))
        return center;

    float lumaNW = LumaAt(pos + float2(-1, -1) * rcp);
    float lumaSE = LumaAt(pos + float2(1, 1) * rcp);
    float lumaNE = LumaAt(pos + float2(1, -1) * rcp);
    float lumaSW = LumaAt(pos + float2(-1, 1) * rcp);

    // Edge orientation (second derivative across rows vs across columns).
    float edgeHorz = abs(lumaNW + lumaSW - 2.0 * lumaW) + 2.0 * abs(lumaN + lumaS - 2.0 * lumaM) + abs(lumaNE + lumaSE - 2.0 * lumaE);
    float edgeVert = abs(lumaNW + lumaNE - 2.0 * lumaN) + 2.0 * abs(lumaW + lumaE - 2.0 * lumaM) + abs(lumaSW + lumaSE - 2.0 * lumaS);
    bool horzSpan = edgeHorz >= edgeVert;

    // Sub-pixel aliasing amount (low-pass of the 3x3 neighbourhood against the centre).
    float subpixA = 2.0 * (lumaN + lumaS + lumaW + lumaE) + (lumaNW + lumaNE + lumaSW + lumaSE);
    float subpixC = saturate(abs(subpixA * (1.0 / 12.0) - lumaM) / range);
    float subpixF = (-2.0 * subpixC + 3.0) * subpixC * subpixC;
    float subpixH = subpixF * subpixF * SUBPIX;

    float luma1 = horzSpan ? lumaN : lumaW;   // neighbour on the negative side of the edge
    float luma2 = horzSpan ? lumaS : lumaE;   // neighbour on the positive side
    float gradient1 = luma1 - lumaM;
    float gradient2 = luma2 - lumaM;
    bool pairN = abs(gradient1) >= abs(gradient2);
    float gradientScaled = 0.25 * max(abs(gradient1), abs(gradient2));
    float lengthSign = horzSpan ? rcp.y : rcp.x;
    if (pairN) lengthSign = -lengthSign;
    float lumaLocalAverage = 0.5 * ((pairN ? luma1 : luma2) + lumaM);

    // Start half a pixel towards the steeper neighbour and walk both ways along the edge.
    float2 posB = pos;
    if (horzSpan) posB.y += lengthSign * 0.5; else posB.x += lengthSign * 0.5;
    float2 offNP = horzSpan ? float2(rcp.x, 0.0) : float2(0.0, rcp.y);
    float2 posN = posB - offNP * STEP_SIZE[0];
    float2 posP = posB + offNP * STEP_SIZE[0];
    float lumaEndN = LumaAt(posN) - lumaLocalAverage;
    float lumaEndP = LumaAt(posP) - lumaLocalAverage;
    bool doneN = abs(lumaEndN) >= gradientScaled;
    bool doneP = abs(lumaEndP) >= gradientScaled;
    [unroll]
    for (int s = 1; s < STEPS; s++)
    {
        if (doneN && doneP)
            break;
        if (!doneN) { posN -= offNP * STEP_SIZE[s]; lumaEndN = LumaAt(posN) - lumaLocalAverage; doneN = abs(lumaEndN) >= gradientScaled; }
        if (!doneP) { posP += offNP * STEP_SIZE[s]; lumaEndP = LumaAt(posP) - lumaLocalAverage; doneP = abs(lumaEndP) >= gradientScaled; }
    }

    float dstN = horzSpan ? pos.x - posN.x : pos.y - posN.y;
    float dstP = horzSpan ? posP.x - pos.x : posP.y - pos.y;
    bool lumaMLTZero = (lumaM - lumaLocalAverage) < 0.0;
    bool directionN = dstN < dstP;
    bool goodSpan = directionN ? ((lumaEndN < 0.0) != lumaMLTZero) : ((lumaEndP < 0.0) != lumaMLTZero);
    float pixelOffset = goodSpan ? (0.5 - min(dstN, dstP) / (dstN + dstP)) : 0.0;
    float finalOffset = max(pixelOffset, subpixH);

    if (horzSpan) pos.y += finalOffset * lengthSign; else pos.x += finalOffset * lengthSign;
    return float4(Tap(pos).rgb, center.a);
}
#endif
)FXAA";
