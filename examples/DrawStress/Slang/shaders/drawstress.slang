float3 cornerColor(uint corner) {
    return float3(corner & 1u, (corner >> 1u) & 1u, (corner >> 2u) & 1u);
}

float4 projectCorner(float3 color, float4x4 mvp) {
    float3 pos = color * float3(2.0f, -2.0f, -2.0f) + float3(-1.0f, 1.0f, 1.0f);
    // Ocarina passes each matrix column as a Slang row.
    return mul(float4(pos, 1.0f), mvp);
}
