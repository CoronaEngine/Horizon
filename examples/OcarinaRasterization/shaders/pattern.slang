// Slang library used by the Ocarina raster example: a soft checkerboard that
// keeps the individual cube faces readable while they rotate.

float checkerFade(float2 uv) {
    float2 cell = floor(uv * float2(6.0f, 3.0f));
    float parity = fmod(cell.x + cell.y, 2.0f);
    return parity < 1.0f ? 1.0f : 0.72f;
}
