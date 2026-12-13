// Fixture for the external shader test: a function, a static global, a struct
// and a function that takes and returns that struct.

static const float3 gTestTint = float3(0.25f, 0.5f, 0.75f);

struct Material {
    float3 albedo;
    float roughness;
};

Material buildMaterial(float3 albedo, float roughness) {
    Material material;
    material.albedo = albedo;
    material.roughness = roughness;
    return material;
}

float3 shadeMaterial(Material material, float2 uv) {
    return material.albedo * (uv.x * material.roughness + uv.y);
}

float3 scaleTint(float2 uv, float scale) {
    return gTestTint * (uv.x * scale + uv.y);
}
