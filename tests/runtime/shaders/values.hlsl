#include "detail/bias.hlsli"

struct SampleValue {
    float2 components;
    float weight;
};

SampleValue makeValue(float x) {
    SampleValue result;
    result.components = float2(x, 1.0);
    result.weight = 2.0;
    return result;
}

float combine(SampleValue v) {
    return v.components.x * v.weight + v.components.y;
}

float corner(float2x3 m) {
    return m[1][2];
}

float adjust(float x);
float adjust(float x) {
    return x + kBias;
}
