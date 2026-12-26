struct SampleValue {
    float single;
};

float extract(SampleValue value) {
    return value.single;
}

float4 paint(float value) {
    return float4(value, 0.0, 1.0 - value, 1.0);
}
