// tint (Dawn's WGSL compiler, Chrome's) on the modules named: any message is an error.
const fs = require('node:fs');
const { create } = require('webgpu');
const gpu = create([]);  // kept: Dawn goes when it does
(async () => {
  const adapter = await gpu.requestAdapter();
  if (!adapter?.features.has('subgroups')) throw new Error('no adapter with subgroups');
  const device = await adapter.requestDevice({ requiredFeatures: ['subgroups'] });
  let bad = 0;
  for (const file of process.argv.slice(2)) {
    const { messages } = await device.createShaderModule({ code: fs.readFileSync(file, 'utf8') }).getCompilationInfo();
    for (const m of messages) console.error(`${file}:${m.lineNum}: ${m.type}: ${m.message}`);
    if (messages.length) bad = 1; else console.log(`tint: ${file} valid`);
  }
  process.exit(bad);
})().catch((e) => { console.error(e); process.exit(1); });
