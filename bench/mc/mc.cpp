// Runs the shaders of this folder on a WebGPU device (wgpu-native's C API), checks them and measures them.
//
//   mc [--dir bench/mc] [--paths 1048576] [--steps 32] [--seeds 32] [--budget 67108864] [--emit FILE]
//
// Checked, against Black-Scholes in f64 (any failure: exit 1): each kernel's mean over the seeds within 4 standard errors
// of the price, and those means no further apart than the paths' own error explains (random numbers shared between paths
// fail here first); the forward's mean and second moment (strike 0: the random numbers' own law); the fused kernel's moments
// the baseline's bit for bit; ESS the number of paths unweighted; the weights' mean 1; the compensated sum against an f64
// sum of the payoffs. Then the table: time (submit to results mapped, pipelines warm), bias, RMSE over the seeds, ESS and
// 1 / (RMSE sqrt(time)). --emit writes the assembled module (naga or tint reads it) and stops.
#include <webgpu.h>
#include <wgpu.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {

[[noreturn]] void die(const std::string& why) {
  std::fprintf(stderr, "mc: %s\n", why.c_str());
  std::exit(1);
}
WGPUStringView view(const char* s) { return {s, std::strlen(s)}; }
std::string text(WGPUStringView s) { return s.data ? std::string(s.data, s.length) : std::string(); }
std::string slurp(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) die("cannot open " + path);
  std::ostringstream s;
  s << f.rdbuf();
  return s.str();
}

struct Params {  // mc.wgsl's, field for field
  float s0, strike, drift, vol;
  uint32_t path_base, path_count, steps, seed;
  float qubit_p[2], qubit_shift[2];
  uint32_t zero, pad[3];
};
static_assert(sizeof(Params) == 64);
constexpr uint32_t kWorkgroup = 64, kGroups = 256, kFloats = 16;  // a workgroup's Moments: 4 vec3f, 16 bytes each

struct Moments {  // p, p^2, w p, w, w^2, (w p)^2
  double p = 0, pp = 0, wp = 0, w = 0, ww = 0, wpwp = 0;
};
struct Run {
  Moments m;
  double ms = 0;
};

struct Option {  // a European call
  double s0 = 100, strike = 105, r = 0.05, sigma = 0.2, T = 1;
  double discount() const { return std::exp(-r * T); }
  double drift() const { return (r - 0.5 * sigma * sigma) * T; }
  double payoff(double z) const { return std::max(0.0, s0 * std::exp(drift() + sigma * std::sqrt(T) * z) - strike); }
  double price() const {
    const auto cdf = [](double x) { return 0.5 * std::erfc(-x / std::sqrt(2.0)); };
    const double v = sigma * std::sqrt(T), d = (std::log(s0 / strike) + r * T) / v + v / 2;
    return s0 * cdf(d) - strike * discount() * cdf(d - v);
  }
  double bestShift() const {  // where payoff times density peaks: the shift that samples the payoff best
    double at = 0, most = -1;
    for (double z = 0; z < 6; z += 1e-3)
      if (const double v = payoff(z) * std::exp(-z * z / 2); v > most) most = v, at = z;
    return at;
  }
};

class Gpu {
 public:
  Gpu() {
    instance_ = wgpuCreateInstance(nullptr);
    WGPURequestAdapterCallbackInfo a{};
    a.mode = WGPUCallbackMode_AllowSpontaneous;
    a.callback = [](WGPURequestAdapterStatus, WGPUAdapter x, WGPUStringView, void* u, void*) { *static_cast<WGPUAdapter*>(u) = x; };
    a.userdata1 = &adapter_;
    WGPURequestAdapterOptions fast{};
    fast.powerPreference = WGPUPowerPreference_HighPerformance;  // a GPU before a software one
    wgpuInstanceRequestAdapter(instance_, &fast, a);  // wgpu-native answers before it returns
    if (!adapter_) die("no WebGPU adapter");
    const auto feature = WGPUFeatureName(WGPUNativeFeature_Subgroup);  // wgpu-native's name for "subgroups"
    subgroups = wgpuAdapterHasFeature(adapter_, feature);
    WGPUAdapterInfo info{};
    wgpuAdapterGetInfo(adapter_, &info);
    name = text(info.device) + (info.adapterType == WGPUAdapterType_CPU ? " (a CPU: its times say nothing about a GPU's)" : "");
    wgpuAdapterInfoFreeMembers(info);

    WGPUDeviceDescriptor d{};
    d.requiredFeatureCount = subgroups, d.requiredFeatures = &feature;
    d.uncapturedErrorCallbackInfo.callback = [](WGPUDevice const*, WGPUErrorType, WGPUStringView m, void*, void*) { die("WebGPU: " + text(m)); };
    WGPURequestDeviceCallbackInfo c{};
    c.mode = WGPUCallbackMode_AllowSpontaneous;
    c.callback = [](WGPURequestDeviceStatus, WGPUDevice x, WGPUStringView m, void* u, void*) {
      if (!x) die("no device: " + text(m));
      *static_cast<WGPUDevice*>(u) = x;
    };
    c.userdata1 = &device_;
    wgpuAdapterRequestDevice(adapter_, &d, c);
    if (!device_) die("no device");
    queue_ = wgpuDeviceGetQueue(device_);
  }
  ~Gpu() {
    wgpuQueueRelease(queue_), wgpuDeviceRelease(device_), wgpuAdapterRelease(adapter_), wgpuInstanceRelease(instance_);
  }
  Gpu(const Gpu&) = delete;
  Gpu& operator=(const Gpu&) = delete;

  WGPUBuffer buffer(uint64_t size, WGPUBufferUsage usage) const {
    WGPUBufferDescriptor d{};
    d.size = size, d.usage = usage;
    return wgpuDeviceCreateBuffer(device_, &d);
  }
  WGPUShaderModule module(const std::string& code) const {
    WGPUShaderSourceWGSL src{};
    src.chain.sType = WGPUSType_ShaderSourceWGSL;
    src.code = {code.data(), code.size()};
    WGPUShaderModuleDescriptor d{};
    d.nextInChain = &src.chain;
    return wgpuDeviceCreateShaderModule(device_, &d);
  }
  template <class F>
  void read(WGPUBuffer b, uint64_t size, F f) const {  // waits for the queue and maps
    bool done = false;
    WGPUBufferMapCallbackInfo c{};
    c.mode = WGPUCallbackMode_AllowSpontaneous;
    c.callback = [](WGPUMapAsyncStatus s, WGPUStringView m, void* u, void*) {
      if (s != WGPUMapAsyncStatus_Success) die("map: " + text(m));
      *static_cast<bool*>(u) = true;
    };
    c.userdata1 = &done;
    wgpuBufferMapAsync(b, WGPUMapMode_Read, 0, size, c);
    while (!done) wgpuDevicePoll(device_, true, nullptr);
    f(static_cast<const float*>(wgpuBufferGetConstMappedRange(b, 0, size)));
    wgpuBufferUnmap(b);
  }
  WGPUDevice device() const { return device_; }
  WGPUQueue queue() const { return queue_; }

  bool subgroups = false;
  std::string name;

 private:
  WGPUInstance instance_ = nullptr;
  WGPUAdapter adapter_ = nullptr;
  WGPUDevice device_ = nullptr;
  WGPUQueue queue_ = nullptr;
};

using Kernel = std::vector<WGPUComputePipeline>;  // its passes, in order

class Bench {
 public:
  Bench(const Gpu& gpu, uint32_t steps, uint32_t maxPaths, uint64_t budget)
      : gpu_(gpu), steps_(steps), chunk_(uint32_t(std::clamp<uint64_t>(budget / steps, kWorkgroup, 1u << 22))) {
    chunk_ = std::min(chunk_, maxPaths);
    const uint64_t dispatches = (uint64_t(maxPaths) + chunk_ - 1) / chunk_;
    params_ = gpu.buffer(sizeof(Params), WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    payoffs_ = gpu.buffer(uint64_t(chunk_) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    sums_ = gpu.buffer(kSums, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    read_ = gpu.buffer(kSums * dispatches, WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead);
    payoffsRead_ = gpu.buffer(uint64_t(chunk_) * 4, WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead);

    WGPUBindGroupLayoutEntry e[3]{};
    WGPUBindGroupEntry b[3]{};
    const WGPUBuffer buffers[3] = {params_, payoffs_, sums_};
    const uint64_t sizes[3] = {sizeof(Params), uint64_t(chunk_) * 4, kSums};
    for (uint32_t i = 0; i < 3; ++i) {
      e[i].binding = b[i].binding = i;
      e[i].visibility = WGPUShaderStage_Compute;
      e[i].buffer.type = i ? WGPUBufferBindingType_Storage : WGPUBufferBindingType_Uniform;
      b[i].buffer = buffers[i], b[i].size = sizes[i];
    }
    WGPUBindGroupLayoutDescriptor l{};
    l.entryCount = 3, l.entries = e;
    layout_ = wgpuDeviceCreateBindGroupLayout(gpu.device(), &l);
    WGPUPipelineLayoutDescriptor p{};
    p.bindGroupLayoutCount = 1, p.bindGroupLayouts = &layout_;
    pipelineLayout_ = wgpuDeviceCreatePipelineLayout(gpu.device(), &p);
    WGPUBindGroupDescriptor g{};
    g.layout = layout_, g.entryCount = 3, g.entries = b;
    group_ = wgpuDeviceCreateBindGroup(gpu.device(), &g);
  }
  ~Bench() {
    for (auto p : pipelines_) wgpuComputePipelineRelease(p);
    wgpuBindGroupRelease(group_), wgpuPipelineLayoutRelease(pipelineLayout_), wgpuBindGroupLayoutRelease(layout_);
    for (auto b : {params_, payoffs_, sums_, read_, payoffsRead_}) wgpuBufferRelease(b);
  }
  Bench(const Bench&) = delete;
  Bench& operator=(const Bench&) = delete;

  WGPUComputePipeline pipeline(WGPUShaderModule mod, const char* entry, bool stepExp = false) {
    WGPUConstantEntry c{};
    c.key = view("STEP_EXP"), c.value = 1;
    WGPUComputePipelineDescriptor d{};
    d.layout = pipelineLayout_;
    d.compute.module = mod, d.compute.entryPoint = view(entry);
    d.compute.constantCount = stepExp, d.compute.constants = &c;
    pipelines_.push_back(wgpuDeviceCreateComputePipeline(gpu_.device(), &d));
    return pipelines_.back();
  }

  Run run(const Kernel& k, const Option& o, uint32_t seed, uint32_t paths, const double (&q)[2], const double (&shift)[2]) {
    Params p{float(o.s0), float(o.strike), float(o.drift()), float(o.sigma * std::sqrt(o.T / steps_)), 0, 0, steps_, seed,
             {float(q[0]), float(q[1])}, {float(shift[0]), float(shift[1])}, 0, {}};
    const auto t0 = std::chrono::steady_clock::now();
    uint64_t at = 0;
    std::vector<uint32_t> groups;
    for (uint32_t base = 0; base < paths; base += p.path_count, at += kSums) {  // each dispatch under the budget
      p.path_base = base, p.path_count = std::min(chunk_, paths - base);
      groups.push_back(std::min(kGroups, (p.path_count + kWorkgroup - 1) / kWorkgroup));
      wgpuQueueWriteBuffer(gpu_.queue(), params_, 0, &p, sizeof p);
      const auto enc = wgpuDeviceCreateCommandEncoder(gpu_.device(), nullptr);
      const auto pass = wgpuCommandEncoderBeginComputePass(enc, nullptr);
      wgpuComputePassEncoderSetBindGroup(pass, 0, group_, 0, nullptr);
      for (auto pipe : k) {
        wgpuComputePassEncoderSetPipeline(pass, pipe);
        wgpuComputePassEncoderDispatchWorkgroups(pass, groups.back(), 1, 1);
      }
      wgpuComputePassEncoderEnd(pass);
      wgpuComputePassEncoderRelease(pass);
      wgpuCommandEncoderCopyBufferToBuffer(enc, sums_, 0, read_, at, kSums);
      submit(enc);
    }
    Run r;
    gpu_.read(read_, at, [&](const float* f) {  // hi + lo, the workgroups summed in f64
      for (std::size_t d = 0; d < groups.size(); ++d)
        for (uint32_t g = 0; g < groups[d]; ++g) {
          const float* x = f + (d * kGroups + g) * kFloats;
          const auto v = [&](int i, int c) { return double(x[4 * i + c]) + double(x[4 * (i + 2) + c]); };
          r.m.p += v(0, 0), r.m.pp += v(0, 1), r.m.wp += v(0, 2), r.m.w += v(1, 0), r.m.ww += v(1, 1), r.m.wpwp += v(1, 2);
        }
    });
    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return r;
  }

  std::vector<float> lastPayoffs(uint32_t n) {  // the baseline's last dispatch
    const auto enc = wgpuDeviceCreateCommandEncoder(gpu_.device(), nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, payoffs_, 0, payoffsRead_, 0, uint64_t(n) * 4);
    submit(enc);
    std::vector<float> out;
    gpu_.read(payoffsRead_, uint64_t(n) * 4, [&](const float* f) { out.assign(f, f + n); });
    return out;
  }
  uint32_t chunk() const { return chunk_; }

 private:
  static constexpr uint64_t kSums = uint64_t(kGroups) * kFloats * 4;
  void submit(WGPUCommandEncoder enc) {
    const auto cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuCommandEncoderRelease(enc);
    wgpuQueueSubmit(gpu_.queue(), 1, &cmd);
    wgpuCommandBufferRelease(cmd);
  }
  const Gpu& gpu_;
  uint32_t steps_, chunk_;
  WGPUBuffer params_{}, payoffs_{}, sums_{}, read_{}, payoffsRead_{};
  WGPUBindGroupLayout layout_{};
  WGPUPipelineLayout pipelineLayout_{};
  WGPUBindGroup group_{};
  std::vector<WGPUComputePipeline> pipelines_;
};

struct Stat {  // of one number a seed
  double mean = 0, se = 0;
};
Stat stat(const std::vector<double>& x) {
  double m = 0, v = 0;
  for (double a : x) m += a / double(x.size());
  for (double a : x) v += (a - m) * (a - m);
  return {m, std::sqrt(v / double(x.size() - 1) / double(x.size()))};
}

bool failed = false;
void check(bool ok, const char* what, const std::string& seen) {
  std::printf("%s %s: %s\n", ok ? "ok  " : "FAIL", what, seen.c_str());
  failed |= !ok;
}
template <class... A>
std::string f(const char* format, A... a) {
  char b[256];
  std::snprintf(b, sizeof b, format, a...);
  return b;
}
bool within(const Stat& s, double ref) { return std::fabs(s.mean - ref) <= 4 * s.se; }
std::string against(const Stat& s, double ref) { return f("%.6f against %.6f (%+.1f standard errors)", s.mean, ref, (s.mean - ref) / s.se); }

}  // namespace

int main(int argc, char** argv) {
  std::string dir = "bench/mc", emit;
  uint32_t paths = 1u << 20, steps = 32, seeds = 32;
  uint64_t budget = 1u << 26;  // the most path-steps a dispatch: a driver resets a GPU that is busy for seconds
  for (int i = 1; i < argc; i += 2) {
    const std::string k = argv[i];
    if (i + 1 >= argc) die(k + " needs a value");
    if (k == "--dir") dir = argv[i + 1];
    else if (k == "--emit") emit = argv[i + 1];
    else if (k == "--paths") paths = uint32_t(std::strtoul(argv[i + 1], nullptr, 10));
    else if (k == "--steps") steps = uint32_t(std::strtoul(argv[i + 1], nullptr, 10));
    else if (k == "--seeds") seeds = uint32_t(std::strtoul(argv[i + 1], nullptr, 10));
    else if (k == "--budget") budget = std::strtoull(argv[i + 1], nullptr, 10);
    else die("unknown option " + k);
  }
  if (paths < 1 || paths > (1u << 30) || steps < 1 || steps > (1u << 20) || seeds < 2) die("paths 1..2^30, steps 1..2^20, seeds 2 or more");

  const auto assemble = [&](const char* reduction) { return slurp(dir + "/" + reduction) + slurp(dir + "/mc.wgsl") + slurp(dir + "/tilt.wgsl"); };
  const std::string portable = assemble("reduce_workgroup.wgsl");
  std::string subgroup = assemble("reduce_subgroup.wgsl");
  if (!emit.empty()) {
    std::ofstream(emit) << portable;
    std::ofstream(emit + ".subgroup") << subgroup;
    return 0;
  }
  // naga (wgpu-native's compiler) has the subgroup functions but does not read their `enable` line yet
  subgroup.erase(0, subgroup.find('\n') + 1);

  const Gpu gpu;
  Bench bench(gpu, steps, paths, budget);
  std::printf("device: %s\n%u paths, %u steps, %u seeds; at most %u paths a dispatch\n\n", gpu.name.c_str(), paths, steps, seeds, bench.chunk());

  const auto mod = gpu.module(portable);
  const auto reduce = bench.pipeline(mod, "classic_reduce");
  const Kernel classic{bench.pipeline(mod, "classic_mc"), reduce}, fused{bench.pipeline(mod, "fused_gbm")},
      tilted{bench.pipeline(mod, "adaptive_qpu_mc")}, stepped{bench.pipeline(mod, "fused_gbm", true)};
  wgpuShaderModuleRelease(mod);
  Kernel fusedSub, reduceSub;
  if (gpu.subgroups) {
    const auto s = gpu.module(subgroup);
    fusedSub = {bench.pipeline(s, "fused_gbm")};
    reduceSub = {bench.pipeline(s, "classic_reduce")};
    wgpuShaderModuleRelease(s);
  }

  const Option call;
  const double none[2] = {0, 0}, best = call.bestShift(), shift[2] = {best, best / 2}, df = call.discount(), ref = call.price();

  // the register, learnt on pilot paths of a seed no measured run uses: the least variance of the weighted payoff
  double q[2] = {0, 0}, least = std::numeric_limits<double>::infinity();
  const uint32_t pilot = std::min(paths, 1u << 14);
  for (double a : {0.0, 0.5, 0.8, 0.9, 0.95})
    for (double b : {0.0, 0.25, 0.5, 0.75}) {
      const double at[2] = {a, b};
      const Moments m = bench.run(tilted, call, 0xffffffffu, pilot, at, shift).m;
      if (const double v = m.wpwp / pilot - std::pow(m.wp / pilot, 2); v < least) least = v, q[0] = a, q[1] = b;
    }
  std::printf("the register learnt on %u pilot paths: P(1) %.2f and %.2f, shifts %.3f and %.3f; weights at most %.0f\n\n", pilot, q[0], q[1], shift[0], shift[1],
              1 / ((1 - q[0]) * (1 - q[1])));

  struct Row {
    const char* name;
    Kernel kernel;
    bool weighted = false;
    std::vector<double> est{}, w{}, ess{}, var{};
    double ms = 0;
    std::vector<Moments> m{};
  };
  std::vector<Row> rows{{"classic_mc", classic}, {"fused_gbm", fused}, {"fused_gbm, exp2 a step", stepped}, {"adaptive_qpu_mc", tilted, true}};
  if (gpu.subgroups) rows.push_back({"fused_gbm, subgroups", fusedSub});
  for (auto& r : rows) bench.run(r.kernel, call, 0, paths, q, shift);  // warm
  for (uint32_t s = 1; s <= seeds; ++s)
    for (auto& r : rows) {  // in turn, so a machine that slows down slows them all
      const Run x = bench.run(r.kernel, call, s, paths, q, shift);
      const double n = paths, mean = x.m.wp / n;
      r.ms += x.ms / seeds;
      r.est.push_back(df * mean), r.w.push_back(x.m.w / n), r.ess.push_back(x.m.w * x.m.w / x.m.ww);
      r.var.push_back(df * df * (x.m.wpwp / n - mean * mean)), r.m.push_back(x.m);
    }

  for (const auto& r : rows) check(within(stat(r.est), ref), r.name, "the price " + against(stat(r.est), ref));
  for (const auto& r : rows) {  // chi-squared over its degrees of freedom: 1, give or take sqrt(2 / (seeds - 1))
    const double spread = std::pow(stat(r.est).se, 2) * seeds / (stat(r.var).mean / paths), slack = 4 * std::sqrt(2.0 / (seeds - 1));
    check(spread < 1 + slack && spread > 1 - slack, r.name, f("the seeds' spread %.2f of what independent paths give", spread));
  }
  const Row &base = rows[0], &fuse = rows[1], &tilt = rows[3];
  bool same = true, whole = true;
  for (uint32_t s = 0; s < seeds; ++s) same &= std::memcmp(&base.m[s], &fuse.m[s], sizeof(Moments)) == 0;
  for (const auto& r : rows)
    for (double e : r.ess) whole &= r.weighted || e == double(paths);
  check(same, "fused_gbm against classic_mc", same ? "every seed's moments bit for bit" : "moments differ");
  check(whole, "ESS unweighted", whole ? "the number of paths" : "not the number of paths");
  check(within(stat(tilt.w), 1), "the weights' mean", against(stat(tilt.w), 1));
  {
    Option forward = call;  // strike 0: the payoff is the price at T itself
    forward.strike = 0;
    std::vector<double> one, two;
    for (uint32_t s = 1; s <= seeds; ++s) {
      const Moments m = bench.run(fused, forward, 1000 + s, paths, none, none).m;
      one.push_back(m.p / paths), two.push_back(m.pp / paths);
    }
    const double e1 = call.s0 / df, e2 = e1 * e1 * std::exp(call.sigma * call.sigma * call.T);
    check(within(stat(one), e1), "the forward's mean", against(stat(one), e1));
    check(within(stat(two), e2), "the forward's second moment", against(stat(two), e2));
  }
  {
    const uint32_t n = std::min(paths, bench.chunk());
    const double gpuSum = bench.run(classic, call, 7, n, none, none).m.p;
    const double subSum = gpu.subgroups ? bench.run(reduceSub, call, 7, n, none, none).m.p : NAN;
    double wide = 0;
    float naive = 0;
    for (float x : bench.lastPayoffs(n)) wide += x, naive += x;
    const auto off = [&](double x) { return std::fabs(x / wide - 1); };
    check(off(gpuSum) < 1e-10, "the sum's drift from f64", f("compensated %.1e, with subgroupAdd %.1e, a plain f32 loop %.1e", off(gpuSum), off(subSum), off(double(naive))));
  }
  {
    std::vector<double> d;
    for (uint32_t s = 0; s < seeds; ++s) d.push_back(rows[2].est[s] - fuse.est[s]);
    std::printf("     an exp2 a step against one a path, the same normals: the price moved %+.1e (+- %.0e)\n", stat(d).mean, stat(d).se);
  }

  std::printf("\n%-24s %9s %11s %10s %10s %10s %12s %12s %8s\n", "kernel", "ms", "mean", "bias", "RMSE", "SE", "ESS", "plain paths", "FOM");
  double fom0 = 0;
  for (const auto& r : rows) {
    double e2 = 0;
    for (double e : r.est) e2 += (e - ref) * (e - ref) / seeds;
    // FOM on the standard error the moments give: the RMSE over a few seeds is itself uncertain (18% at 16, 13% at 32)
    const double se = std::sqrt(stat(r.var).mean / paths), fom = 1 / (se * std::sqrt(r.ms / 1000));
    if (&r == &base) fom0 = fom;
    std::printf("%-24s %9.2f %11.6f %+10.1e %10.2e %10.2e %12.0f %12.0f %7.2fx\n", r.name, r.ms, stat(r.est).mean, stat(r.est).mean - ref, std::sqrt(e2), se,
                stat(r.ess).mean, paths * stat(base.var).mean / stat(r.var).mean, fom / fom0);
  }
  std::printf("\nFOM: 1 / (error * sqrt(seconds)), classic_mc's 1.00x (%.1f). plain paths: unweighted paths of the same error\n", fom0);
  return failed;
}
