// Fixture for the external shader test: one function and one static global.

static const float3 gTestTint = float3(0.25f, 0.5f, 0.75f);

float3 scaleTint(float2 uv, float scale) {
    return gTestTint * (uv.x * scale + uv.y);
}
