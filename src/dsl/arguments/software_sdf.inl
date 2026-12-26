// Included by software_scene.cpp inside namespace ocarina.
namespace {
namespace sdf {

// Layout shared with the software traversal shader. All offsets are bytes
// from the start of Header, except Brick::base, which counts Surface records.
struct Header {
    float origin[3], cell_size;
    uint32_t dims[3], field_offset;
    uint32_t brick_offset, surface_offset, primitive_count, surface_count;
    uint32_t reserved[4];
};

struct Brick {
    uint32_t mask[2], base;
};

struct Surface {
    uint32_t primitive, bary;
};
static_assert(sizeof(Header) == 64 && sizeof(Brick) == 12 && sizeof(Surface) == 8);
constexpr uint32_t empty = UINT32_MAX;
constexpr float band = 1.f;

// Store the first two vertex weights. Rounding must not make the implicit
// third weight negative, even at a shared edge.
uint32_t pack_bary(float w0, float w1) {
    uint32_t a = uint32_t(std::clamp(w0, 0.f, 1.f) * 65535.f + .5f);
    uint32_t b = uint32_t(std::clamp(w1, 0.f, 1.f) * 65535.f + .5f);
    return a | (std::min(b, 65535u - a) << 16u);
}

struct Sample {
    float distance2;
    Surface surface;
};

// Work in voxel units with integer coordinates at sample centers. Project
// the band onto the dominant plane so a sloping wall takes O(area) work.
void rasterize(std::vector<Sample> &samples, const uint3 &dims, float radius,
               uint32_t primitive, float3 a, float3 b, float3 c) {
    const auto ab = b - a, ac = c - a, bc = c - b;
    const auto n = cross(ab, ac);
    const float area2 = dot(n, n);
    if (area2 <= std::numeric_limits<float>::min()) return;
    const auto normal = n / std::sqrt(area2);
    const auto grad_b = cross(ac, n) / area2, grad_c = cross(n, ab) / area2;
    const auto ab_proj = ab / dot(ab, ab), ac_proj = ac / dot(ac, ac), bc_proj = bc / dot(bc, bc);
    const auto lo = max(make_float3(0.f), min(a, min(b, c)) - radius);
    const auto hi = min(make_float3(float(dims.x - 1), float(dims.y - 1), float(dims.z - 1)),
                        max(a, max(b, c)) + radius);
    uint32_t z = std::abs(normal.y) > std::abs(normal.x) ? 1u : 0u;
    if (std::abs(normal.z) > std::abs(normal[z])) z = 2u;
    const uint32_t x = (z + 1u) % 3u, y = (z + 2u) % 3u;
    const uint32_t stride[] = {1u, dims.x, dims.x * dims.y};
    const auto slope = normal / normal[z];
    const float reach = radius / std::abs(normal[z]);
    float3 p;
    for (int j = int(std::ceil(lo[y])); j <= int(hi[y]); ++j) {
        p[y] = float(j);
        for (int i = int(std::ceil(lo[x])); i <= int(hi[x]); ++i) {
            p[x] = float(i);
            const float plane = a[z] - (p[x] - a[x]) * slope[x] - (p[y] - a[y]) * slope[y];
            const int start = int(std::ceil(std::max(lo[z], plane - reach)));
            const int end = int(std::floor(std::min(hi[z], plane + reach)));
            for (int k = start; k <= end; ++k) {
                p[z] = float(k);
                auto &sample = samples[i * stride[x] + j * stride[y] + k * stride[z]];
                const auto ap = p - a;
                const float height = dot(ap, normal);
                float d2 = height * height;
                if (d2 >= std::abs(sample.distance2)) continue;
                float w1 = dot(ap, grad_b), w2 = dot(ap, grad_c);
                float w0 = 1.f - w1 - w2;
                if (w0 < 0.f || w1 < 0.f || w2 < 0.f) {
                    // A projected point outside the triangle is closest
                    // to a segment (including its two endpoints).
                    auto segment = [](float3 delta, float3 edge, float t) {
                        auto v = delta - edge * t;
                        return dot(v, v);
                    };
                    float t = std::clamp(dot(ap, ab_proj), 0.f, 1.f);
                    d2 = segment(ap, ab, t);
                    w0 = 1.f - t;
                    w1 = t;
                    t = std::clamp(dot(ap, ac_proj), 0.f, 1.f);
                    if (float d = segment(ap, ac, t); d < d2) {
                        d2 = d;
                        w0 = 1.f - t;
                        w1 = 0.f;
                    }
                    t = std::clamp(dot(p - b, bc_proj), 0.f, 1.f);
                    if (float d = segment(p - b, bc, t); d < d2) {
                        d2 = d;
                        w0 = 0.f;
                        w1 = 1.f - t;
                    }
                }
                if (d2 <= radius * radius && d2 < std::abs(sample.distance2))
                    sample = {std::copysign(d2, height), {primitive, pack_bary(w0, w1)}};
            }
        }
    }
}

// Exact separable squared Euclidean distance transform of the surface mask.
// Each scanline is the lower envelope of parabolas cost(q) + (x-q)^2.
// The sign travels with the nearest seed. A cost of zero means no seed,
// otherwise its magnitude is squared distance + 1 (including the seed).
std::vector<int> distances(const std::vector<Sample> &samples, uint3 dims) {
    std::vector<int> field(samples.size());
    for (size_t i = 0; i < samples.size(); ++i) {
        if (samples[i].surface.primitive != empty)
            field[i] = samples[i].distance2 < 0.f ? -1 : 1;
    }
    struct Parabola {
        int center, cost, start;
    };
    std::vector<Parabola> hull(std::max({dims.x, dims.y, dims.z}));
    size_t stride = 1;
    for (uint32_t axis = 0; axis != 3; ++axis) {
        const int n = int(dims[axis]);
        for (size_t block = 0; block < field.size(); block += stride * n) {
            for (size_t line = block; line < block + stride; ++line) {
                int count = 0;
                for (int x = 0; x < n; ++x) {
                    int cost = field[line + x * stride];
                    if (!cost) continue;
                    int start = 0;
                    while (count) {
                        const auto &prev = hull[count - 1];
                        int q = prev.center;
                        int delta = std::abs(cost) - std::abs(prev.cost) + x * x - q * q;
                        start = int(std::ceil(float(delta) / float(2 * (x - q))));
                        if (start > prev.start) break;
                        --count;
                    }
                    if (!count) start = 0;
                    if (start < n) hull[count++] = {x, cost, start};
                }
                if (!count) continue;
                int best = 0;
                for (int x = 0; x < n; ++x) {
                    if (best + 1 < count && hull[best + 1].start <= x) ++best;
                    int dx = x - hull[best].center;
                    int cost = hull[best].cost;
                    field[line + x * stride] = cost + (cost < 0 ? -dx * dx : dx * dx);
                }
            }
        }
        stride *= n;
    }
    return field;
}

int8_t quantize(const Sample &sample, int cost) {
    if (!cost) return 127;
    // The closest surface point has a seed center within half a voxel
    // diagonal. Subtracting that bound gives a safe far-field distance.
    float d = sample.surface.primitive != empty
                  ? std::sqrt(std::abs(sample.distance2))
                  : std::max(band, std::sqrt(float(std::abs(cost) - 1)) - .8660254f);
    int magnitude = std::min(127, int(d * 16.f));
    return int8_t(cost < 0 ? -magnitude : magnitude);
}

}// namespace sdf
}// namespace

static SoftwareMeshData build_sdf_mesh(std::span<const float3> vertices,
                                       std::span<const Triangle> triangles, uint32_t resolution) {
    SoftwareMeshData result;
    if (triangles.empty()) return result;
    auto lo = make_float3(std::numeric_limits<float>::max());
    auto hi = -lo;
    for (auto [i, j, k] : triangles) {
        for (auto index : {i, j, k}) {
            if (index >= vertices.size()) throw std::out_of_range("Triangle index exceeds vertex view");
            auto v = vertices[index];
            if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
                throw std::invalid_argument("Non-finite SDF vertex");
            lo = min(lo, v);
            hi = max(hi, v);
        }
    }

    // Use cubic cells but fit each axis independently. Two empty cells on
    // both sides keep open and zero-thickness meshes inside the trace box.
    resolution = std::clamp(resolution, 1u, 256u);
    const float3 extent = hi - lo;
    const float longest = std::max({extent.x, extent.y, extent.z});
    const float cell = longest > 0.f ? longest / float(resolution) : 1.f;
    if (!std::isfinite(cell) || cell <= 0.f) throw std::invalid_argument("Invalid SDF cell size");
    auto dimension = [&](float e) {
        return (std::min(resolution, uint32_t(std::ceil(e / cell))) + 7u) & ~3u;
    };
    const uint3 dims = make_uint3(dimension(extent.x), dimension(extent.y), dimension(extent.z));
    const float3 size = make_float3(float(dims.x), float(dims.y), float(dims.z)) * cell;
    result.minimum = lo - (size - extent) * .5f;
    result.maximum = result.minimum + size;
    const uint32_t count = dims.x * dims.y * dims.z;
    std::vector<sdf::Sample> samples(count, {std::numeric_limits<float>::max(), {sdf::empty, 0u}});
    auto center = [&](uint32_t v) { return (vertices[v] - result.minimum) / cell - .5f; };
    const auto n = detail::checked_dimension(triangles.size());
    for (uint32_t id = 0; id < n; ++id) {
        auto [i, j, k] = triangles[id];
        sdf::rasterize(samples, dims, sdf::band, id, center(i), center(j), center(k));
    }

    auto field = sdf::distances(samples, dims);
    uint32_t active = 0;
    for (auto &sample : samples) active += sample.surface.primitive != sdf::empty;
    const uint32_t bricks = count / 64u;
    const uint32_t brick_offset = sizeof(sdf::Header) + count;
    const uint32_t surface_offset = detail::checked_dimension(aligned16(brick_offset + bricks * sizeof(sdf::Brick)));
    const auto &origin = result.minimum;
    const sdf::Header header{{origin.x, origin.y, origin.z}, cell,
                             {dims.x, dims.y, dims.z}, sizeof(sdf::Header),
                             brick_offset, surface_offset, n, active, {}};
    result.bytes.resize(surface_offset + active * sizeof(sdf::Surface));
    auto *data = result.bytes.data();
    std::memcpy(data, &header, sizeof(header));
    for (uint32_t i = 0; i < count; ++i)
        data[header.field_offset + i] = std::byte(uint8_t(sdf::quantize(samples[i], field[i])));

    // Visit in bit order so the shader can index the packed surface array
    // using the popcount of the preceding occupied bits in this brick.
    uint32_t next = 0, index = 0;
    for (uint32_t z = 0; z < dims.z; z += 4) {
        for (uint32_t y = 0; y < dims.y; y += 4) {
            for (uint32_t x = 0; x < dims.x; x += 4) {
                sdf::Brick brick{{}, next};
                for (uint32_t bit = 0; bit < 64; ++bit) {
                    uint32_t i = x + (bit & 3u) + dims.x * (y + ((bit >> 2u) & 3u) + dims.y * (z + (bit >> 4u)));
                    const auto &s = samples[i].surface;
                    if (s.primitive == sdf::empty) continue;
                    brick.mask[bit >> 5u] |= 1u << (bit & 31u);
                    std::memcpy(data + surface_offset + next++ * sizeof(s), &s, sizeof(s));
                }
                std::memcpy(data + brick_offset + index++ * sizeof(brick), &brick, sizeof(brick));
            }
        }
    }
    return result;
}
