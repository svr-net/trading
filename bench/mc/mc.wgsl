// A European call on geometric Brownian motion by Monte Carlo, the whole path kept in registers. This file is the core;
// a module is one reduction (reduce_workgroup.wgsl or reduce_subgroup.wgsl: `reduce`) before it and, when wanted,
// tilt.wgsl after it (mc.cpp puts them together).
//
//   classic_mc, classic_reduce   the baseline, not fused: every path's payoff to storage, then a second pass sums them
//   fused_gbm                    the same paths summed as they are made: nothing but the workgroup's moments to storage

struct Params {      // 64 bytes: uniform rules, the host's struct field for field
  s0: f32,
  strike: f32,
  drift: f32,        // (r - sigma^2 / 2) T, the whole path's
  vol: f32,          // sigma sqrt(T / steps), a step's
  path_base: u32,    // the dispatch's first path: a long run is several dispatches (a watchdog's limit)
  path_count: u32,
  steps: u32,
  seed: u32,
  qubit_p: vec2f,    // tilt.wgsl: the chance each qubit measures 1
  qubit_shift: vec2f,  // and the shift of the path's normal it then adds
  zero: u32,         // 0, which the compiler cannot know (see `opaque`)
}
@group(0) @binding(0) var<uniform> params: Params;
@group(0) @binding(1) var<storage, read_write> payoffs: array<f32>;
@group(0) @binding(2) var<storage, read_write> sums: array<Moments>;

const WG = 64u;
const LOG2E = 1.4426950408889634;

// false: the log price summed and one exp2 at the end (exact for constant volatility). true: an exp2 a step, what a
// price-dependent volatility needs: its rounding compounds, a bias the host measures.
override STEP_EXP: bool = false;

// ---- the random numbers: a counter hashed to 4 words (pcg4d, Jarzynski & Olano 2020). No state, so no two paths can
// run into the same stretch of one sequence, as generators seeded `seed ^ hash(path)` on a 2^32 cycle do.
fn pcg_round(c: vec4u) -> vec4u {  // one word after another, each on the new values before it
  var v = c;
  v.x += v.y * v.w;
  v.y += v.z * v.x;
  v.z += v.x * v.y;
  v.w += v.y * v.z;
  return v;
}
fn pcg4d(c: vec4u) -> vec4u {
  var v = c * 1664525u + 1013904223u;
  v = pcg_round(v);
  v ^= v >> vec4u(16u);
  return pcg_round(v);
}

// Standard normals, the inverse of the normal CDF (Giles 2010, single precision). The top bit is the sign (the hash's
// low bits are its weak ones: as signs they were shared between paths), the other 31 the tail probability u in (0, 1/2):
// the upper tail is as fine as the lower and neither 0 nor 1 can come up, so there is no clamp.
fn normal4(bits: vec4u) -> vec4f {
  let u = (vec4f(bits & vec4u(0x7fffffffu)) + 0.5) * 0x1p-32;
  let w = -log(4.0 * u * (1.0 - u));
  let a = w - 2.5;
  var p = 2.81022636e-08 * a + 3.43273939e-07;
  p = p * a - 3.5233877e-06;
  p = p * a - 4.39150654e-06;
  p = p * a + 0.00021858087;
  p = p * a - 0.00125372503;
  p = p * a - 0.00417768164;
  p = p * a + 0.246640727;
  p = p * a + 1.50140941;
  let b = sqrt(w) - 3.0;
  var q = -0.000200214257 * b + 0.000100950558;
  q = q * b + 0.00134934322;
  q = q * b - 0.00367342844;
  q = q * b + 0.00573950773;
  q = q * b - 0.0076224613;
  q = q * b + 0.00943887047;
  q = q * b + 1.00167406;
  q = q * b + 2.83297682;
  let z = 1.4142135623730951 * (1.0 - 2.0 * u) * select(q, p, w < vec4f(5.0));
  return select(z, -z, bits > vec4u(0x7fffffffu));
}

// ---- a path, its normals each shifted by `shift` (0: the model's own law)
struct Path { payoff: f32, zsum: f32 }
fn walk(path: u32, shift: f32) -> Path {
  let drift = params.drift / f32(params.steps) * LOG2E;
  var zsum = 0.0;
  var s = params.s0;
  for (var i = 0u; i < params.steps; i += 4u) {
    let live = vec4u(i, i + 1u, i + 2u, i + 3u) < vec4u(params.steps);
    let z = select(vec4f(0.0), normal4(pcg4d(vec4u(path, i, params.seed, 0u))) + shift, live);
    zsum += (z.x + z.y) + (z.z + z.w);
    if (STEP_EXP) {
      let f = select(vec4f(1.0), exp2(drift + params.vol * LOG2E * z), live);
      s = s * f.x * f.y * f.z * f.w;
    }
  }
  if (!STEP_EXP) { s = params.s0 * exp2((params.drift + params.vol * zsum) * LOG2E); }
  return Path(max(s - params.strike, 0.0), zsum);
}

// ---- the moments, each a compensated pair hi + lo: p, p^2, w p | w, w^2, (w p)^2
struct Moments { hi: array<vec3f, 2>, lo: array<vec3f, 2> }

// WGSL lets a compiler reorder float sums, and one does (Mesa: (a + b) - a becomes b), which leaves a compensation of
// nothing. A value passed through an integer operation it cannot foresee stays as it was rounded.
fn opaque(x: vec3f) -> vec3f { return bitcast<vec3f>(bitcast<vec3u>(x) ^ vec3u(params.zero)); }
fn add1(hi: vec3f, lo: vec3f, x: vec3f, xlo: vec3f) -> array<vec3f, 2> {  // Knuth's TwoSum
  let s = opaque(hi + x);
  let b = opaque(s - hi);
  return array<vec3f, 2>(s, lo + xlo + ((hi - opaque(s - b)) + (x - b)));
}
fn merge(a: Moments, b: Moments) -> Moments {
  let m = add1(a.hi[0], a.lo[0], b.hi[0], b.lo[0]);
  let n = add1(a.hi[1], a.lo[1], b.hi[1], b.lo[1]);
  return Moments(array<vec3f, 2>(m[0], n[0]), array<vec3f, 2>(m[1], n[1]));
}
fn sample(p: f32, w: f32) -> Moments {
  let wp = w * p;
  return Moments(array<vec3f, 2>(vec3f(p, p * p, wp), vec3f(w, w * w, wp * wp)), array<vec3f, 2>());
}

// Each entry walks its invocation's paths: gid, gid + stride, ... under path_count, whatever the count.
@compute @workgroup_size(WG)
fn classic_mc(@builtin(global_invocation_id) id: vec3u, @builtin(num_workgroups) n: vec3u) {
  for (var k = id.x; k < params.path_count; k += n.x * WG) {
    payoffs[k] = walk(params.path_base + k, 0.0).payoff;
  }
}

@compute @workgroup_size(WG)
fn classic_reduce(@builtin(global_invocation_id) id: vec3u, @builtin(num_workgroups) n: vec3u,
                  @builtin(workgroup_id) wg: vec3u, @builtin(local_invocation_index) li: u32) {
  var m = Moments();
  for (var k = id.x; k < params.path_count; k += n.x * WG) { m = merge(m, sample(payoffs[k], 1.0)); }
  reduce(m, wg.x, li);
}

@compute @workgroup_size(WG)
fn fused_gbm(@builtin(global_invocation_id) id: vec3u, @builtin(num_workgroups) n: vec3u,
             @builtin(workgroup_id) wg: vec3u, @builtin(local_invocation_index) li: u32) {
  var m = Moments();
  for (var k = id.x; k < params.path_count; k += n.x * WG) {
    m = merge(m, sample(walk(params.path_base + k, 0.0).payoff, 1.0));
  }
  reduce(m, wg.x, li);
}
