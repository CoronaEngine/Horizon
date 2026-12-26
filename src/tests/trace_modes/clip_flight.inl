// The tape contains (eye.xyz, ray count, rays) for each frame. Frame zero
// warms up the pipeline. Later frames reuse the same Accel and executor.
void flight(const Accel &scene, const char *input, const char *output, TraceMode mode) {
    std::ifstream tape(input, std::ios::binary);
    std::ofstream out(output, std::ios::binary);
    tape.exceptions(std::ios::failbit | std::ios::badbit);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    Kernel closest = [](Var<Accel> as, BufferVar<Ray> in, BufferVar<TriangleHit> hits, BufferVar<float> t) {
        Uint i = dispatch_id();
        Float d = 0.f;
        hits.write(i, as.trace_closest(in.read(i), d));
        t.write(i, d);
    };
    auto shader = compile_kernel(closest, ComputePipeline<>::capabilities(), "software-flight", {mode});
    TraceDispatch pipeline(shader, mode);
    HardwareExecutor gpu;
    HardwareExecutor::TimestampPool pool(3);
    require(pool.supported(), "flight GPU timestamps unavailable");

    for (uint frame = 0; tape.peek() != std::ifstream::traits_type::eof(); ++frame) {
        float3 eye;
        uint32_t n;
        tape.read(reinterpret_cast<char *>(&eye), 3 * sizeof(float));
        tape.read(reinterpret_cast<char *>(&n), sizeof(n));
        require(n && n <= 10000000, "invalid flight ray count");
        std::vector<Ray> rays(n);
        tape.read(reinterpret_cast<char *>(rays.data()), n * sizeof(Ray));
        HardwareBuffer in(rays, test::storage), hits(n, sizeof(TriangleHit), test::storage),
            distances(n, sizeof(float), test::storage);

        const auto begin = Clock::now();
        auto update = detail::update_clipmap(scene, eye);
        const auto cpu = elapsed(begin);
        const auto args = shader.encode(n, scene, in, hits, distances);
        gpu << pool.write(0);
        for (auto &command : update.commands) gpu << std::move(command);
        gpu << pool.write(1);
        pipeline.enqueue(gpu, args);
        gpu << pool.write(2);
        gpu.commit().wait();
        std::array<uint64_t, 3> ticks;
        require(pool.read(ticks), "flight timestamps missing");
        auto ms = [&](size_t i) {
            return double((ticks[i + 1] - ticks[i]) & pool.validMask()) * pool.periodNs() * 1e-6;
        };
        const double update_ms = update.commands.empty() ? 0. : ms(0), closest_ms = ms(1);

        std::vector<TriangleHit> records(n);
        std::vector<float> t(n);
        require(hits.copyToData(records) && distances.copyToData(t), "flight readback failed");
        for (uint i = 0; i < n; ++i) {
            const auto &hit = records[i];
            if (hit.is_miss()) require(test::has_miss_payload(hit) && t[i] == 0.f, "invalid miss");
            else require(t[i] >= rays[i].t_min() && t[i] <= rays[i].t_max() && hit.bary.x >= -1e-5f &&
                         hit.bary.y >= -1e-5f && hit.bary.x + hit.bary.y <= 1.00001f, "invalid hit");
        }
        out.write(reinterpret_cast<const char *>(records.data()), n * sizeof(TriangleHit));
        out.write(reinterpret_cast<const char *>(t.data()), n * sizeof(float));
        auto [fine, mid, coarse] = update.bricks;
        std::cout << "FLIGHT frame=" << frame << " rays=" << n << " bricks=" << fine + mid + coarse
                  << " cpu_ms=" << cpu << " update_ms=" << update_ms << " closest_ms=" << closest_ms
                  << " total_ms=" << update_ms + closest_ms << std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(18));
    }
    out.close();
}
