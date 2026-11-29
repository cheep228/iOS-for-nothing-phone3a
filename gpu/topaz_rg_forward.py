# Patch ~/ios-port/xnu/iokit/Kernel/arm/TopazAdreno.cpp: redwood_gpu_* forward to VolcanoAdreno's backend when active.
import re, sys
p = sys.argv[1] if len(sys.argv) > 1 else '/root/ios-port/xnu/iokit/Kernel/arm/TopazAdreno.cpp'
s = open(p).read()
if 'volcano_rg_active' in s:
    print('already'); sys.exit(0)
decl = '''
extern "C" {
bool volcano_rg_active(void);
bool volcano_rg_ready(void);
bool volcano_rg_parameter(uint32_t which, uint64_t *value);
uint64_t volcano_rg_address(uint64_t size);
void volcano_rg_address_free(uint64_t address, uint64_t size);
bool volcano_rg_map(uint64_t address, uint64_t phys, bool read_only);
void volcano_rg_mapped(void);
void volcano_rg_unmap(uint64_t address, uint64_t size);
bool volcano_rg_done(uint32_t fence);
uint32_t volcano_rg_last(void);
uint32_t volcano_rg_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count);
void volcano_rg_report(const char *why);
void volcano_rg_stop(void);
}
'''
fw = {
    'redwood_gpu_identity(void)': 'return false;',
    'redwood_gpu_ready(void)': 'return volcano_rg_ready();',
    'redwood_gpu_parameter(uint32_t which, uint64_t *value)': 'return volcano_rg_parameter(which, value);',
    'redwood_gpu_address(uint64_t size)': 'return volcano_rg_address(size);',
    'redwood_gpu_address_free(uint64_t address, uint64_t size)': 'volcano_rg_address_free(address, size); return;',
    'redwood_gpu_map(uint64_t address, uint64_t phys, bool read_only)': 'return volcano_rg_map(address, phys, read_only);',
    'redwood_gpu_mapped(void)': 'volcano_rg_mapped(); return;',
    'redwood_gpu_unmap(uint64_t address, uint64_t size)': 'volcano_rg_unmap(address, size); return;',
    'redwood_gpu_done(uint32_t fence)': 'return volcano_rg_done(fence);',
    'redwood_gpu_last(void)': 'return volcano_rg_last();',
    'redwood_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)': 'return volcano_rg_submit(addresses, words, count);',
    'redwood_gpu_report(const char *why)': 'volcano_rg_report(why); return;',
    'redwood_gpu_stop(void)': 'volcano_rg_stop(); return;',
}
for sig, body in fw.items():
    a = '\n' + sig + '\n{\n'
    assert s.count(a) == 1, sig
    s = s.replace(a, a + '\tif (volcano_rg_active()) {\n\t\t' + body + '\n\t}\n')
# declarations before the first definition
i = s.index('\nredwood_gpu_identity(void)\n')
i = s.rindex('\n', 0, i - 1)
s = s[:i] + decl + s[i:]
open(p, 'w').write(s)
print('ok')
