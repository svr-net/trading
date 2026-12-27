// Importance sampling whose proposal is a simulated 2-qubit register (an ordinary GPU computation, no quantum device):
// each path measures the two qubits, and each 1 shifts all its normals. The path's normal total W is then drawn from a
// mixture of 4 normals with known chances, so its weight is the exact likelihood ratio to the model's law, never
// clamped, and at most 1 / P(00). The register is set by the host from pilot paths of another seed: a register changed,
// or a draw retried, on the path's own outcome would change the law the weight is computed for.
@compute @workgroup_size(WG)
fn adaptive_qpu_mc(@builtin(global_invocation_id) id: vec3u, @builtin(num_workgroups) n: vec3u,
                   @builtin(workgroup_id) wg: vec3u, @builtin(local_invocation_index) li: u32) {
  let p = params.qubit_p;
  let s = params.qubit_shift;
  let chance = vec4f((1.0 - p.x) * (1.0 - p.y), p.x * (1.0 - p.y), (1.0 - p.x) * p.y, p.x * p.y);  // 00, 10, 01, 11
  let shift = vec4f(0.0, s.x, s.y, s.x + s.y);
  let root = sqrt(f32(params.steps));
  var m = Moments();
  for (var k = id.x; k < params.path_count; k += n.x * WG) {
    let path = params.path_base + k;
    let u = (vec2f(pcg4d(vec4u(path, 0u, params.seed, 1u)).xy >> vec2u(8u)) + 0.5) * 0x1p-24;
    let one = select(vec2f(0.0), s, u < p);
    let r = walk(path, (one.x + one.y) / root);
    let w = 1.0 / dot(chance, exp(shift * (r.zsum / root) - 0.5 * shift * shift));
    m = merge(m, sample(r.payoff, w));
  }
  reduce(m, wg.x, li);
}
