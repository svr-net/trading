// The workgroup's moments summed by a tree in workgroup memory, compensated at every node: runs on every WebGPU device.
var<workgroup> node: array<Moments, WG>;

fn reduce(m: Moments, wg: u32, li: u32) {
  node[li] = m;
  for (var half = WG / 2u; half > 0u; half /= 2u) {
    workgroupBarrier();
    if (li < half) { node[li] = merge(node[li], node[li + half]); }
  }
  if (li == 0u) { sums[wg] = node[0]; }
}
