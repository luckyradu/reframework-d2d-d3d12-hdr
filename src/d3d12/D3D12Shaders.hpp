#pragma once

const char* D3D12_VERT_SHADER = R"(
cbuffer vert_buffer : register(b0) {
    float4x4 mvp;
};

struct VS_INPUT {
    float2 pos : POSITION;
    float4 color : COLOR;
    float2 uv : TEXCOORD;
};

struct PS_INPUT {
    float4 pos : SV_POSITION;
    float4 color : COLOR;
    float2 uv : TEXCOORD;
};

PS_INPUT main(VS_INPUT input) {
    PS_INPUT output;
    output.pos = mul(mvp, float4(input.pos.xy, 0.0f, 1.0f));
    output.color = input.color;
    output.uv = input.uv;
    return output;
}
)";

const char* D3D12_PIX_SHADER = R"(
cbuffer hud_buffer : register(b1) {
    uint mode;        // 0: sRGB, 1: scRGB, 2: HDR10
    float white_nits; // what the scripts' 0xFF is worth
    float2 padding;   // keeps the block 16 byte aligned
};

struct PS_INPUT {
    float4 pos : SV_POSITION;
    float4 color : COLOR;
    float2 uv : TEXCOORD;
};

SamplerState sampler0 : register(s0);
Texture2D texture0 : register(t0);

float3 srgb_to_linear(float3 color) {
    color = saturate(color);
    return lerp(color / 12.92, pow((color + 0.055) / 1.055, 2.4), step(0.04045, color));
}

// Linear BT.709 to BT.2020, the primaries HDR10 codes its colors in.
float3 rec709_to_rec2020(float3 color) {
    return float3(
        dot(color, float3(0.6274, 0.3293, 0.0433)),
        dot(color, float3(0.0691, 0.9195, 0.0114)),
        dot(color, float3(0.0164, 0.0880, 0.8956)));
}

// SMPTE ST 2084, where 1.0 is 10000 nits.
float3 linear_to_pq(float3 color) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;

    const float3 p = pow(saturate(color), m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

// Vertex colors have straight alpha, textures premultiplied, and the blend expects premultiplied.
float4 main(PS_INPUT input) : SV_TARGET {
    float4 color = float4(input.color.rgb * input.color.a, input.color.a) * texture0.Sample(sampler0, input.uv);

    // The swap chain takes the colors as the scripts write them.
    if (mode == 0) {
        return color;
    }

    if (color.a <= 0.0) {
        return 0.0;
    }

    // Without the alpha: both color spaces code the color, not how much of it is there.
    const float3 straight = saturate(color.rgb / color.a);
    const float3 linear_color = srgb_to_linear(straight);

    // scRGB: linear light, where 1.0 is 80 nits.
    // HDR10: PQ-encoded BT.2020, where 1.0 is 10000 nits.
    const float3 hdr = mode == 1 ? linear_color * (white_nits / 80.0)
                                 : linear_to_pq(rec709_to_rec2020(linear_color * (white_nits / 10000.0)));

    return float4(hdr * color.a, color.a);
}
)";
