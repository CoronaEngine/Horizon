// Fixture for the external shader test: one function, one static global and a
// struct that must be mirrored into a usable C++ aggregate.

static const float3 gTestTint = float3(0.25f, 0.5f, 0.75f);

struct Material {
    float3 albedo;
    float roughness;
};

float3 scaleTint(float2 uv, float scale) {
    Material material = { gTestTint, 0.75f };
    return material.albedo * (uv.x * scale + uv.y);
}