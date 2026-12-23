#include "rt_internal.h"

// ---------------------------------------------------------------------------
// Map Key / Value Extraction Helpers (for std::map and std::set)
// ---------------------------------------------------------------------------
static V map_column(V map, int offset) {
    V slots[2] = {VUNIT, VUNIT};
    LmFrame frame = {lm_top, slots, 2};
    lm_top = &frame;
    slots[0] = lm_map_pairs(map);
    slots[1] = lm_list_sized(lm_map_len(map));
    for (int i = 0; i < size(slots[1]); i++) lm_list_put(slots[1], i, at(slots[0], 2 * i + offset));
    return lm_return(&frame, slots[1]);
}

V instar_sys_map_keys(int n, V *args) {
    if (n < 1 || args[0].kind != V_MAP) return v_list(0, NULL);
    return map_column(args[0], 0);
}

V instar_sys_map_values(int n, V *args) {
    if (n < 1 || args[0].kind != V_MAP) return v_list(0, NULL);
    return map_column(args[0], 1);
}
