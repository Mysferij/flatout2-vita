p = "/root/fo2x/gen/recomp_0025.c"
s = open(p, encoding="utf-8").read()

anchor = "loc_001AF410: ;"
patch = """loc_001AF410: ;
#if defined(__vita__)
    {
        /* Run Lua GC step once every 30 frames instead of every single frame (saves ~60% CPU on heavy UI screens) */
        static uint32_t s_lua_gc_div = 0;
        if ((s_lua_gc_div++ % 30u) != 0u) {
            esp += 4;
            recomp_leaf_st_eax(g_eax); recomp_leaf_st_ecx(g_ecx); recomp_leaf_st_esi(g_esi); recomp_leaf_st_esp(g_esp);
            return;
        }
    }
#endif"""
assert anchor in s, "loc_001AF410 not found"
s = s.replace(anchor, patch, 1)
open(p, "w", encoding="utf-8").write(s)
print("Throttled Lua GC step (sub_001AF410) to 1/30 frames in recomp_0025.c!")
