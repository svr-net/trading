// The network's kernels on the GPU through WebGPU (wgpu-native v22.1, its C API): the same network as events::Mlp,
// its weights and Adam's moments kept on the GPU, the batch's rows one invocation each.
//
//   forward    a row through the three layers (tanh): its hidden activations kept for the way back, its outputs
//   delta      a row's way back: the hidden layers' deltas from the outputs' gradient (the host's loss)
//   gradAdam   a weight each: its gradient summed over the batch's rows, then its Adam step, in one pass (no atomics:
//              every weight is one invocation's alone, so the sums are the same on every run)
//
// train() is forward, the outputs read back for the loss's gradient (the host's lossGrad, as on the CPU), then delta
// and gradAdam. Built only with OFM_WEBGPU (CMake -DOFM_WEBGPU=ON), run with ofm_events --gpu.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

#include <webgpu/webgpu.h>
#include <wgpu/wgpu.h>

#include "events/events.hpp"

namespace events {

namespace wgsl {

// the parameters every kernel reads (16-byte aligned: a uniform buffer)
constexpr const char* kParams = R"(
struct Params { n: u32, nIn: u32, nH: u32, nOut: u32, t: u32, p0: u32, p1: u32, p2: u32, lr: f32, b1c: f32, b2c: f32, invn: f32, decay: f32, q0: f32, q1: f32, q2: f32 };
@group(0) @binding(0) var<uniform> P: Params;
)";

// the weights' blocks: W1 [nH x nIn], b1 [nH], W2 [nH x nH], b2 [nH], W3 [nOut x nH], b3 [nOut]
constexpr const char* kOffsets = R"(
fn oB1() -> u32 { return P.nH * P.nIn; }
fn oW2() -> u32 { return oB1() + P.nH; }
fn oB2() -> u32 { return oW2() + P.nH * P.nH; }
fn oW3() -> u32 { return oB2() + P.nH; }
fn oB3() -> u32 { return oW3() + P.nOut * P.nH; }
fn nW() -> u32 { return oB3() + P.nOut; }
)";

constexpr const char* kForward = R"(
@group(0) @binding(1) var<storage, read> W: array<f32>;
@group(0) @binding(2) var<storage, read> X: array<f32>;
@group(0) @binding(3) var<storage, read_write> H1: array<f32>;
@group(0) @binding(4) var<storage, read_write> H2: array<f32>;
@group(0) @binding(5) var<storage, read_write> Y: array<f32>;
@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) id: vec3<u32>) {
  let r = id.x;
  if (r >= P.n) { return; }
  for (var i = 0u; i < P.nH; i++) {
    var s = W[oB1() + i];
    for (var k = 0u; k < P.nIn; k++) { s += W[i * P.nIn + k] * X[r * P.nIn + k]; }
    H1[r * P.nH + i] = tanh(s);
  }
  for (var i = 0u; i < P.nH; i++) {
    var s = W[oB2() + i];
    for (var k = 0u; k < P.nH; k++) { s += W[oW2() + i * P.nH + k] * H1[r * P.nH + k]; }
    H2[r * P.nH + i] = tanh(s);
  }
  for (var i = 0u; i < P.nOut; i++) {
    var s = W[oB3() + i];
    for (var k = 0u; k < P.nH; k++) { s += W[oW3() + i * P.nH + k] * H2[r * P.nH + k]; }
    Y[r * P.nOut + i] = s;
  }
}
)";

constexpr const char* kDelta = R"(
@group(0) @binding(1) var<storage, read> W: array<f32>;
@group(0) @binding(2) var<storage, read> H1: array<f32>;
@group(0) @binding(3) var<storage, read> H2: array<f32>;
@group(0) @binding(4) var<storage, read> DY: array<f32>;
@group(0) @binding(5) var<storage, read_write> D1: array<f32>;
@group(0) @binding(6) var<storage, read_write> D2: array<f32>;
@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) id: vec3<u32>) {
  let r = id.x;
  if (r >= P.n) { return; }
  for (var i = 0u; i < P.nH; i++) {
    var s = 0.0;
    for (var o = 0u; o < P.nOut; o++) { s += DY[r * P.nOut + o] * W[oW3() + o * P.nH + i]; }
    let h = H2[r * P.nH + i];
    D2[r * P.nH + i] = s * (1.0 - h * h);
  }
  for (var i = 0u; i < P.nH; i++) {
    var s = 0.0;
    for (var j = 0u; j < P.nH; j++) { s += D2[r * P.nH + j] * W[oW2() + j * P.nH + i]; }
    let h = H1[r * P.nH + i];
    D1[r * P.nH + i] = s * (1.0 - h * h);
  }
}
)";

constexpr const char* kGradAdam = R"(
@group(0) @binding(1) var<storage, read_write> W: array<f32>;
@group(0) @binding(2) var<storage, read_write> MV: array<f32>;
@group(0) @binding(3) var<storage, read> X: array<f32>;
@group(0) @binding(4) var<storage, read> H1: array<f32>;
@group(0) @binding(5) var<storage, read> H2: array<f32>;
@group(0) @binding(6) var<storage, read> DY: array<f32>;
@group(0) @binding(7) var<storage, read> D1: array<f32>;
@group(0) @binding(8) var<storage, read> D2: array<f32>;
@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) id: vec3<u32>) {
  let p = id.x;
  if (p >= nW()) { return; }
  var g = 0.0;
  if (p < oB1()) {
    let i = p / P.nIn; let k = p % P.nIn;
    for (var r = 0u; r < P.n; r++) { g += D1[r * P.nH + i] * X[r * P.nIn + k]; }
  } else if (p < oW2()) {
    let i = p - oB1();
    for (var r = 0u; r < P.n; r++) { g += D1[r * P.nH + i]; }
  } else if (p < oB2()) {
    let q = p - oW2(); let i = q / P.nH; let k = q % P.nH;
    for (var r = 0u; r < P.n; r++) { g += D2[r * P.nH + i] * H1[r * P.nH + k]; }
  } else if (p < oW3()) {
    let i = p - oB2();
    for (var r = 0u; r < P.n; r++) { g += D2[r * P.nH + i]; }
  } else if (p < oB3()) {
    let q = p - oW3(); let i = q / P.nH; let k = q % P.nH;
    for (var r = 0u; r < P.n; r++) { g += DY[r * P.nOut + i] * H2[r * P.nH + k]; }
  } else {
    let i = p - oB3();
    for (var r = 0u; r < P.n; r++) { g += DY[r * P.nOut + i]; }
  }
  g = g * P.invn + P.decay * W[p];
  let m = 0.9 * MV[2u * p] + 0.1 * g;
  let v = 0.999 * MV[2u * p + 1u] + 0.001 * g * g;
  MV[2u * p] = m;
  MV[2u * p + 1u] = v;
  W[p] -= P.lr * (m / P.b1c) / (sqrt(v / P.b2c) + 1e-8);
}
)";

}  // namespace wgsl

// The network on the GPU: initialised from a CPU network's weights (the same start), the same forward and train.
class GpuMlp {
 public:
  std::size_t nIn, nH, nOut;
  float lr, decay;
  explicit GpuMlp(const Mlp& init) : nIn(init.nIn), nH(init.nH), nOut(init.nOut), lr(init.lr), decay(init.decay), nWeights_(init.w.size()) {
    instance_ = wgpuCreateInstance(nullptr);
    if (!instance_) throw std::runtime_error("WebGPU: no instance");
    WGPURequestAdapterOptions ao{};
    ao.powerPreference = WGPUPowerPreference_HighPerformance;
    wgpuInstanceRequestAdapter(  // wgpu-native answers before it returns
        instance_, &ao, [](WGPURequestAdapterStatus s, WGPUAdapter a, char const* msg, void* u) {
          auto* self = static_cast<GpuMlp*>(u);
          if (s == WGPURequestAdapterStatus_Success) self->adapter_ = a;
          else self->why_ = msg ? msg : "";
        },
        this);
    if (!adapter_) throw std::runtime_error("WebGPU: no adapter (" + why_ + ")");
    WGPUDeviceDescriptor dd{};
    wgpuAdapterRequestDevice(
        adapter_, &dd, [](WGPURequestDeviceStatus s, WGPUDevice d, char const* msg, void* u) {
          auto* self = static_cast<GpuMlp*>(u);
          if (s == WGPURequestDeviceStatus_Success) self->device_ = d;
          else self->why_ = msg ? msg : "";
        },
        this);
    if (!device_) throw std::runtime_error("WebGPU: no device (" + why_ + ")");
    queue_ = wgpuDeviceGetQueue(device_);
    forward_ = pipeline(wgsl::kForward), delta_ = pipeline(wgsl::kDelta), gradAdam_ = pipeline(wgsl::kGradAdam);
    params_ = buffer(64, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    W_ = buffer(4 * nWeights_, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc);
    MV_ = buffer(8 * nWeights_, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    wgpuQueueWriteBuffer(queue_, W_, 0, init.w.data(), 4 * nWeights_);
    const std::vector<float> zero(2 * nWeights_, 0.0f);
    wgpuQueueWriteBuffer(queue_, MV_, 0, zero.data(), 8 * nWeights_);
  }
  ~GpuMlp() {
    for (WGPUBuffer b : {params_, W_, MV_, X_, H1_, H2_, Y_, DY_, D1_, D2_, read_})
      if (b) wgpuBufferRelease(b);
    for (WGPUComputePipeline p : {forward_, delta_, gradAdam_})
      if (p) wgpuComputePipelineRelease(p);
    if (queue_) wgpuQueueRelease(queue_);
    if (device_) wgpuDeviceRelease(device_);
    if (adapter_) wgpuAdapterRelease(adapter_);
    if (instance_) wgpuInstanceRelease(instance_);
  }
  GpuMlp(const GpuMlp&) = delete;
  GpuMlp& operator=(const GpuMlp&) = delete;

  // n rows of in (n x nIn) into Y (n x nOut)
  template <class Par>
  void forward(const float* in, std::size_t n, float* Y, const Par&) {
    if (!n) return;
    rows(n), setParams(n), upload(X_, in, n * nIn);
    run(forward_, {params_, W_, X_, H1_, H2_, Y_}, groups(n));
    download(Y_, Y, n * nOut);
  }
  // n rows, lossGrad(r, y, dy) the loss's gradient at row r's outputs (0: masked); one Adam step on their mean
  template <class Par, class LossGrad>
  void train(const float* in, std::size_t n, const LossGrad& lossGrad, const Par& par, std::size_t) {
    if (!n) return;
    std::vector<float> y(n * nOut), dy(n * nOut);
    forward(in, n, y.data(), par);
    for (std::size_t r = 0; r < n; ++r) lossGrad(r, y.data() + r * nOut, dy.data() + r * nOut);
    ++t_;
    setParams(n), upload(DY_, dy.data(), n * nOut);
    run(delta_, {params_, W_, H1_, H2_, DY_, D1_, D2_}, groups(n));
    run(gradAdam_, {params_, W_, MV_, X_, H1_, H2_, DY_, D1_, D2_}, groups(nWeights_));
  }

 private:
  std::size_t nWeights_, cap_ = 0, t_ = 0;
  std::string why_;  // the last refusal's message
  WGPUInstance instance_ = nullptr;
  WGPUAdapter adapter_ = nullptr;
  WGPUDevice device_ = nullptr;
  WGPUQueue queue_ = nullptr;
  WGPUComputePipeline forward_ = nullptr, delta_ = nullptr, gradAdam_ = nullptr;
  WGPUBuffer params_ = nullptr, W_ = nullptr, MV_ = nullptr, X_ = nullptr, H1_ = nullptr, H2_ = nullptr, Y_ = nullptr, DY_ = nullptr, D1_ = nullptr, D2_ = nullptr,
             read_ = nullptr;

  static std::uint32_t groups(std::size_t n) { return std::uint32_t((n + 63) / 64); }
  WGPUBuffer buffer(std::size_t bytes, WGPUBufferUsageFlags usage) {
    WGPUBufferDescriptor d{};
    d.usage = usage, d.size = (bytes + 15) / 16 * 16;
    return wgpuDeviceCreateBuffer(device_, &d);
  }
  WGPUComputePipeline pipeline(const char* body) {
    const std::string src = std::string(wgsl::kParams) + wgsl::kOffsets + body;
    WGPUShaderModuleWGSLDescriptor w{};
    w.chain.sType = WGPUSType_ShaderModuleWGSLDescriptor, w.code = src.c_str();
    WGPUShaderModuleDescriptor md{};
    md.nextInChain = &w.chain;
    WGPUShaderModule m = wgpuDeviceCreateShaderModule(device_, &md);
    WGPUComputePipelineDescriptor pd{};
    pd.compute.module = m, pd.compute.entryPoint = "main";
    WGPUComputePipeline p = wgpuDeviceCreateComputePipeline(device_, &pd);
    wgpuShaderModuleRelease(m);
    if (!p) throw std::runtime_error("WebGPU: a kernel did not compile");
    return p;
  }
  void rows(std::size_t n) {  // the batch's buffers, grown to n rows when needed
    if (n <= cap_) return;
    for (WGPUBuffer* b : {&X_, &H1_, &H2_, &Y_, &DY_, &D1_, &D2_, &read_})
      if (*b) wgpuBufferRelease(*b), *b = nullptr;
    cap_ = n;
    const auto st = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
    X_ = buffer(4 * n * nIn, st), H1_ = buffer(4 * n * nH, st), H2_ = buffer(4 * n * nH, st), Y_ = buffer(4 * n * nOut, st);
    DY_ = buffer(4 * n * nOut, st), D1_ = buffer(4 * n * nH, st), D2_ = buffer(4 * n * nH, st);
    read_ = buffer(4 * n * nOut, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
  }
  void setParams(std::size_t n) {
    struct {
      std::uint32_t n, nIn, nH, nOut, t, p0, p1, p2;
      float lr, b1c, b2c, invn, decay, q0, q1, q2;
    } p{std::uint32_t(n), std::uint32_t(nIn), std::uint32_t(nH), std::uint32_t(nOut), std::uint32_t(t_), 0, 0, 0, lr,
        1.0f - std::pow(0.9f, float(std::max<std::size_t>(1, t_))), 1.0f - std::pow(0.999f, float(std::max<std::size_t>(1, t_))), 1.0f / float(n), decay, 0, 0, 0};
    wgpuQueueWriteBuffer(queue_, params_, 0, &p, sizeof p);
  }
  void upload(WGPUBuffer b, const float* data, std::size_t count) { wgpuQueueWriteBuffer(queue_, b, 0, data, 4 * count); }
  void run(WGPUComputePipeline p, std::initializer_list<WGPUBuffer> bufs, std::uint32_t x) {
    std::vector<WGPUBindGroupEntry> e;
    std::uint32_t k = 0;
    for (WGPUBuffer b : bufs) {
      WGPUBindGroupEntry be{};
      be.binding = k++, be.buffer = b, be.offset = 0, be.size = wgpuBufferGetSize(b);
      e.push_back(be);
    }
    WGPUBindGroupDescriptor bd{};
    bd.layout = wgpuComputePipelineGetBindGroupLayout(p, 0), bd.entryCount = e.size(), bd.entries = e.data();
    WGPUBindGroup g = wgpuDeviceCreateBindGroup(device_, &bd);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device_, nullptr);
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, nullptr);
    wgpuComputePassEncoderSetPipeline(pass, p);
    wgpuComputePassEncoderSetBindGroup(pass, 0, g, 0, nullptr);
    wgpuComputePassEncoderDispatchWorkgroups(pass, x, 1, 1);
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);  // before the encoder finishes: a live pass keeps its command buffer in use
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(queue_, 1, &cmd);
    wgpuCommandBufferRelease(cmd), wgpuCommandEncoderRelease(enc);
    wgpuBindGroupRelease(g), wgpuBindGroupLayoutRelease(bd.layout);
  }
  void download(WGPUBuffer b, float* out, std::size_t count) {
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device_, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, b, 0, read_, 0, (4 * count + 15) / 16 * 16);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(queue_, 1, &cmd);
    wgpuCommandBufferRelease(cmd), wgpuCommandEncoderRelease(enc);
    int state = 0;  // 0 waiting, 1 mapped, 2 failed
    wgpuBufferMapAsync(
        read_, WGPUMapMode_Read, 0, (4 * count + 15) / 16 * 16, [](WGPUBufferMapAsyncStatus s, void* u) { *static_cast<int*>(u) = s == WGPUBufferMapAsyncStatus_Success ? 1 : 2; },
        &state);
    while (!state) wgpuDevicePoll(device_, true, nullptr);
    if (state != 1) throw std::runtime_error("WebGPU: a read back failed");
    std::memcpy(out, wgpuBufferGetConstMappedRange(read_, 0, (4 * count + 15) / 16 * 16), 4 * count);
    wgpuBufferUnmap(read_);
  }
};

}  // namespace events
