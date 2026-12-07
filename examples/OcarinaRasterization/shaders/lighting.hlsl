// HLSL library used by the Ocarina raster example. `gAmbient` is a static
// global: the DSL reads it through ExternalShader::variable(), everything else
// goes through shadeAlbedo().

static const float3 gAmbient = float3(0.10f, 0.12f, 0.16f);

float3 shadeAlbedo(float3 albedo, float3 normal) {
    float3 lightDirection = normalize(float3(0.4f, 0.7f, 0.6f));
    float diffuse = saturate(dot(normalize(normal), lightDirection));
    return albedo * (0.35f + 0.65f * diffuse);
}
