// One workgroup transforms one line. The input is captured before any
// output is stored, so three dispatches can share one scratch buffer.
struct ClipPush {
    uint64_t grid, triangles, jobs, pages, surfaces, scratch;
    int3 lower;
    uint first;
    uint3 bricks;
    uint cells;
    float cellSize;
    uint textureIndex, axis, invalidate;
    int3 retainedLo;
    uint removedFirst;
    int3 retainedHi;
    uint removedCount;
};
[[vk::push_constant]] ConstantBuffer<ClipPush> clip;
OC_STORAGE_IMAGES [vk::image_format("r8")] RWTexture3D<float> fields[];

// The largest supported level has 192 cells plus two eight-cell halos.
groupshared uint samples[208];

[shader("compute")]
[numthreads(128, 1, 1)]
void main(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    uint3 dims = clip.bricks * 4u + 16u;
    uint3 strides = uint3(1u, dims.x, dims.x * dims.y);
    uint3 start = clip.axis == 0u ? uint3(0u, group.x, group.y) :
                  clip.axis == 1u ? uint3(group.x + 8u, 0u, group.y) :
                                   uint3(group.x + 8u, group.y + 8u, 0u);
    uint base = start.x + dims.x * (start.y + dims.y * start.z);
    uint stride = strides[clip.axis], width = dims[clip.axis];
    uint* scratch = (uint*)clip.scratch;
    for (uint i = lane; i < width; i += 128u)
        samples[i] = scratch[base + stride * i];
    AllMemoryBarrierWithGroupSync();

    for (uint x = lane + 8u; x < width - 8u; x += 128u) {
        uint best = samples[x];
        // Separable min-plus squared Euclidean distance, truncated to
        // eight cells along each axis. Preserve the winning seed's side.
        [unroll] for (uint i = 1u; i <= 8u; ++i) {
            uint candidate = min(samples[x - i], samples[x + i]);
            best = min(best, candidate + ((i * i) << 8u));
        }
        if (clip.axis != 2u) {
            scratch[base + stride * x] = best;
        } else {
            uint distance2 = best >> 8u;
            float q = 127.f;
            if (distance2 <= 64u) {
                // With a 1.5-cell band the closest seed is no farther than
                // the surface. Reflect its closest point about this sample
                // into the positive octant and write it as c + r (floor
                // and fraction). If |r| < 1.5, c is a seed. Else every
                // r_i > .5, so incrementing the smallest c_i gives a seed
                // (error^2 < 2 + .5^2) still inside radius |c + r|.
                q = distance2 == 0u ? float((best & 255u) >> 1u) :
                    min(127.f, floor(16.f * max(1.5f, sqrt(float(distance2)))));
                // Interpolate magnitudes across sheets. The sign and gradient
                // remain in the Hermite samples of the surface bricks.
            }
            int3 cell = clip.lower * 4 + int3(group.x, group.y, x - 8u);
            int n = int(clip.cells);
            uint3 ring = uint3(abs(cell)) % uint(n);
            ring = select((cell < 0) & (ring != 0u), uint(n) - ring, ring);
            fields[clip.textureIndex][ring] = (128.f + q) * (1.f / 255.f);
        }
    }
}
