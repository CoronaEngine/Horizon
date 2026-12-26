// Negative test. Lowering this call would create an untracked descriptor heap.
float lookup(uint index) {
    DescriptorHandle<StructuredBuffer<float> > handle =
        (DescriptorHandle<StructuredBuffer<float> >)uint2(index, 0);
    return handle[0];
}
