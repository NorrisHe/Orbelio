#extension GL_KHR_shader_subgroup_arithmetic : require
#extension GL_KHR_shader_subgroup_ballot : require

shared uint subgroupScanTotals[64];

// Two-level subgroup inclusive scan for 256-invocation compute workgroups (2 barriers total).
uint workgroupInclusiveAdd256(uint value) {
    uint inclusive = subgroupInclusiveAdd(value);
    if (gl_SubgroupInvocationID == gl_SubgroupSize - 1u) {
        subgroupScanTotals[gl_SubgroupID] = inclusive;
    }
    barrier();
    if (gl_SubgroupID == 0u) {
        uint total = gl_SubgroupInvocationID < gl_NumSubgroups ? subgroupScanTotals[gl_SubgroupInvocationID] : 0u;
        uint scanned = subgroupExclusiveAdd(total);
        if (gl_SubgroupInvocationID < gl_NumSubgroups) {
            subgroupScanTotals[gl_SubgroupInvocationID] = scanned;
        }
        if (gl_NumSubgroups > gl_SubgroupSize) {
            uint running = subgroupBroadcast(scanned + total, gl_SubgroupSize - 1u);
            for (uint base = gl_SubgroupSize; base < gl_NumSubgroups; base += gl_SubgroupSize) {
                uint idx = base + gl_SubgroupInvocationID;
                uint t = idx < gl_NumSubgroups ? subgroupScanTotals[idx] : 0u;
                uint s = subgroupExclusiveAdd(t);
                if (idx < gl_NumSubgroups) {
                    subgroupScanTotals[idx] = running + s;
                }
                running += subgroupBroadcast(s + t, gl_SubgroupSize - 1u);
            }
        }
    }
    barrier();
    return inclusive + subgroupScanTotals[gl_SubgroupID];
}
