enable subgroups;
// The same with subgroupAdd (the device's "subgroups" feature). subgroupAdd is a plain f32 sum: what it rounds off is
// lost, so this is the faster reduction where subgroups are wide, not the exact one (the host prints its drift).
var<workgroup> node: array<Moments, WG>;
var<workgroup> used: atomic<u32>;

fn reduce(m: Moments, wg: u32, li: u32) {
  if (li == 0u) { atomicStore(&used, 0u); }  // WGSL starts it at 0; wgpu-native left the last workgroup's count
  workgroupBarrier();
  let s = Moments(array<vec3f, 2>(subgroupAdd(m.hi[0]), subgroupAdd(m.hi[1])),
                  array<vec3f, 2>(subgroupAdd(m.lo[0]), subgroupAdd(m.lo[1])));
  if (subgroupExclusiveAdd(1u) == 0u) {  // the first of its subgroup (naga has no subgroupElect)
    node[atomicAdd(&used, 1u)] = s;
  }
  workgroupBarrier();
  if (li == 0u) {
    var t = node[0];
    for (var i = 1u; i < atomicLoad(&used); i += 1u) { t = merge(t, node[i]); }
    sums[wg] = t;
  }
}
