// HLSL library used by the Ocarina raster example. It shows the three things an
// external shader can export: a struct, functions and a static global.

struct Material {
    float3 albedo;
    float roughness;
};

static const float3 gAmbient = float3(0.10f, 0.12f, 0.16f);

Material buildMaterial(float3 albedo, float roughness) {
    Material material;
    material.albedo = albedo;
    material.roughness = roughness;
    return material;
}

// Takes and returns the shader's own struct type.
float3 shadeMaterial(Material material, float3 normal) {
    float3 lightDirection = normalize(float3(0.4f, 0.7f, 0.6f));
    float diffuse = saturate(dot(normalize(normal), lightDirection));
    float specular = 1.0f - material.roughness * 0.5f;
    return material.albedo * (0.35f + 0.65f * diffuse) * specular;
}

float3 shadeAlbedo(float3 albedo, float3 normal) {
    float3 lightDirection = normalize(float3(0.4f, 0.7f, 0.6f));
    float diffuse = saturate(dot(normalize(normal), lightDirection));
    return albedo * (0.35f + 0.65f * diffuse);
}
