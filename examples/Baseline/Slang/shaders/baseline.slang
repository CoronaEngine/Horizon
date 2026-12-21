// Ocarina passes each matrix column as a Slang row.
float4 projectVertex(float3 pos, float4x4 transform) {
    return mul(float4(pos, 1.0f), transform);
}
