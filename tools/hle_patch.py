"""Puts native versions of hot game functions (runtime/hle_game.c) in front of the generated ones: in each generated file
given, function f_<addr> becomes f_<addr>_gen and a wrapper takes its name:
    void f_<addr>(R5900 *c) { if (!hle_<name>(c)) f_<addr>_gen(c); }
hle_<name> returns 0 when it cannot run (then the generated code does). Run after tools/emit_c.py and tools/narrow.py
(narrow.py leaves the wrapper as it is: it calls an unknown function). Running it twice changes nothing.

usage: python hle_patch.py out/gen_*.c out_narrow/gen_*.c"""
import re
import sys

# address -> native function (runtime/hle_game.c)
NATIVE = {
    0x00177ed0: "hle_worldClipCubeToFrustum",
    0x001cd898: "hle_gamePositionVisible",
    0x001712f8: "hle_vqDecompress",
    0x00187798: "hle_waterStep",                  # runtime/hle_water.c
    # the world's drawing (runtime/hle_draw.c)
    0x0017ab38: "hle_worldDrawWorld", 0x00179b40: "hle_drawWorldPolyset", 0x00179248: "hle_drawWorldObject", 0x0013de48: "hle_lightSetupAmbientOnly",
    0x0013e230: "hle_lightSetupForWorld", 0x0013cb88: "hle_lightResetOptionalParams", 0x0016c680: "hle_modelDrawCharacter", 0x00161df0: "hle_evaluateAnimation", 0x0013f930: "hle_drawObjectsTask",
    0x00159150: "hle_matMul3333", 0x00159220: "hle_matMul4444", 0x00156230: "hle_matMul3334", 0x00156348: "hle_matMul3444", 0x001564b8: "hle_matMul3434",
    0x00175d88: "hle_makeCollisionList", 0x00176378: "hle_worldFindHeight", 0x00175fe0: "hle_worldFindStandHeight",
    0x001448e8: "hle_memInit",
    0x003044fc: "hle_strcmp", 0x00304168: "hle_strcasecmp", 0x00304cfc: "hle_strlen", 0x003052d8: "hle_strrchr", 0x00303f50: "hle_sscanf",
    0x00303930: "hle_longjmp", 0x0025e3a8: "hle_megatile",   # setjmp / longjmp: see TEXT
    0x0010d428: "hle_evHit", 0x001a2740: "hle_evHit",   # somebody is hurt: for the measurements by kind of frame
    0x00190a48: "hle_fps30",                       # engineFrameEnd
    0x001913d8: "hle_aiSteps", 0x00191770: "hle_runTasks", 0x0024b7f8: "hle_stepOnly", 0x002ce1a0: "hle_stepOnly",   # the PC version above 60 pictures a second (runtime/hle_fps.c)
    0x001cb820: "hle_loadPlayerLumps", 0x00195560: "hle_playerCheckArmorCacheRaces",   # a save whose hero looks different from the one in play
    # 16:9 (runtime/hle_game.c, "16:9")
    0x0015eb80: "hle_drawAddToList",
    0x00159390: "hle_wsMakeView", 0x00159410: "hle_wsMakeView", 0x001594b0: "hle_wsMakeView",
    0x00177810: "hle_wsSetFrustum",
    0x00192f38: "hle_menuRun", 0x001934a8: "hle_menuDraw",   # the touch buttons' page in Options
    # online play (runtime/hle_net.c)
    0x002caf30: "hle_textDraw",
    0x002dcc68: "hle_netModule",
    0x00129f00: "hle_cmpState",
    0x002cc4a8: "hle_commProcess",
    0x002e45c0: "hle_netInitLib", 0x002e5d60: "hle_netInitLib", 0x002e5e28: "hle_netInitLib", 0x002e5400: "hle_netInitLib", 0x002e53b8: "hle_netInitLib", 0x002e5c58: "hle_netInitLib", 0x002e58a8: "hle_netIfList", 0x002e5930: "hle_netIfCtl", 0x002e5348: "hle_netCreate", 0x002e56d0: "hle_netSendTo", 0x002e5510: "hle_netRecvFrom", 0x001c8098: "hle_runFrontEnd",
    0x00172588: "hle_textureAllocateCacheBuffer",
    0x00172558: "hle_textureFreeCacheBuffer",
    **{a: f"hle_ws_{a:08x}" for a in (0x0016d6d8, 0x0016d978, 0x0016e658, 0x0016e860, 0x0016ec08, 0x0016e448, 0x0016e050, 0x00172f88, 0x0015c628,
                                      0x001c2480, 0x001a1e58, 0x00196fc8, 0x001c45d0, 0x001d9460, 0x002013d0, 0x00201df8, 0x00231ac0, 0x002329a0)},
}


# reloadDMA hands the frame's packets to the VIF1 DMA six at a time, each batch ended by an interrupt that starts the next: the PS2 kept
# only that many textures in its small memory. Here a batch is a job of its own: runtime/hle_draw.c sets how many (CON_VIFBATCH).
# engineFrameEnd looks every frame at 5120 bytes of the stack's end, one by one, whether something wrote there: ee_stack_mark (hle_draw.c)
# compares them in one go and lets the loop start at its last byte.
# engineFrameEnd does not wait for a vblank after a late frame: ee_frame_late, ee_frame_steps (runtime/hle_game.c).
# map::draw leaves out the rows and strips of the automap's cells nothing of which can be seen: ee_map_strip (runtime/hle_game.c).
# item::create starts its walks of the item tables at the right row: ee_item_row (runtime/hle_draw.c).
# The game's one setjmp call takes the host's stack position with it: runtime/hle_game.c.
TEXT = [("0025e3a8", " f_003038d8(c);", " f_003038d8(c); ee_setjmp(ee_jb);", "/* setjmp: tools/hle_patch.py */\n"),
        ("0015ed18", " < 6);", " < ee_vif_batch);", "extern int ee_vif_batch;   /* tools/hle_patch.py */\n"),
        ("00190a48", "  L_00190a90:;\n", "  r16 = ee_stack_mark(c); r3 = r20 + r16; L_00190a90:;\n", "uint32_t ee_stack_mark(R5900 *c);   /* tools/hle_patch.py */\n"),
        ("00190a48", "((uint64_t)(int64_t)(int32_t)r17) == 0; if (bt) { goto L_00190c58; }", "((uint64_t)(int64_t)(int32_t)r17) == 0 || ee_frame_late(c); if (bt) { goto L_00190c58; }", "int ee_frame_late(R5900 *c);   /* tools/hle_patch.py */\n"),
        ("00190a48", "EE_S32(p28 - 4024, (uint32_t)(((uint64_t)h2 << 32) | r2));", "EE_S32(p28 - 4024, ee_frame_steps((uint32_t)(((uint64_t)h2 << 32) | r2)));", "uint32_t ee_frame_steps(uint32_t n);   /* tools/hle_patch.py */\n"),
        ("001c3ec0", "(int64_t)(int32_t)EE_L32(p28 - 13640)); if (bt)", "(int64_t)(int32_t)ee_blink(EE_L32(p28 - 13640))); if (bt)", "uint32_t ee_blink(uint32_t frame);   /* tools/hle_patch.py */\n"),
        ("0015c628", "L_0015d570:;\n", "L_0015d570:;\n  { int k_ = ee_map_strip(c, r29); if (k_ < 0) goto L_0015dcd0; f21.f = (float)k_; }\n", "int ee_map_strip(R5900 *c, uint32_t sp);   /* tools/hle_patch.py */\n"),
        ("00105f60", "(int64_t)(int32_t)(0x330000u));\n", "(int64_t)(int32_t)(0x330000u));\n  r17 = ee_item_row(c, 0x32b320, r29);\n", "uint32_t ee_item_row(R5900 *c, uint32_t table, uint32_t name);   /* tools/hle_patch.py */\n"),
        ("00105f60", "(int64_t)(int32_t)(0x320000u));\n", "(int64_t)(int32_t)(0x320000u));\n  r17 = ee_item_row(c, 0x31fbe0, r20);\n", "uint32_t ee_item_row(R5900 *c, uint32_t table, uint32_t name);   /* tools/hle_patch.py (2) */\n")]

# The table of the texture cache's pages: its place and their number are variables (CON_TEXCACHE, runtime/hle_game.c). (function, uses of the place, of the number)
TEXC = [("0016f5e8", 6, 2), ("0016f8b8", 5, 4), ("00170538", 1, 1), ("00170f88", 1, 1), ("001729c8", 1, 0), ("0016d520", 1, 1), ("00171138", 1, 1), ("00172760", 1, 1)]
TEXD = "extern int uc_off, uc_pages;   /* tools/hle_patch.py */\n"
TEXR = [(" + 24192)", " + uc_off)"), (" + 24196)", " + uc_off + 4)"), (" < 1280)", " < uc_pages)"), (" < 1279)", " < uc_pages - 1)"), (" + 1279)", " + uc_pages - 1)")]


def patch(path, text=True):
    src = open(path, encoding="utf-8", errors="surrogateescape").read()
    n = 0
    for a, old, new, decl in TEXT if text else TEXT[:1]:   # setjmp: both forms
        m = re.search(rf"^void f_{a}(_gen)?\(R5900 \*c\) \{{\n", src, re.M)
        if m and decl not in src:
            i = m.start(); e = src.index("\n}\n", i); assert src[i:e].count(old) == 1
            src = src[:i] + decl + src[i:e].replace(old, new) + src[e:]; n += 1
    for a, places, numbers in TEXC if text else []:
        m = re.search(rf"^void f_{a}(_gen)?\(R5900 \*c\) \{{\n", src, re.M)
        if m and not src[:m.start()].endswith(TEXD):
            i = m.start(); e = src.index("\n}\n", i); b = src[i:e]
            k = [b.count(o) for o, _ in TEXR]; assert (k[0] + k[1], sum(k[2:])) == (places, numbers), (a, k)
            for o, w in TEXR:
                b = b.replace(o, w)
            src = src[:i] + TEXD + b + src[e:]; n += 1
    for addr, name in NATIVE.items():
        f = f"f_{addr:08x}"
        if f"void {f}_gen(R5900 *c) {{" in src:
            continue
        m = re.search(rf"^void {f}\(R5900 \*c\) \{{\n", src, re.M)
        if not m:
            continue
        end = src.index("\n}\n", m.end()) + 3
        body = src[m.start():end].replace(f"void {f}(R5900 *c) {{", f"void {f}_gen(R5900 *c) {{", 1)
        prof = re.search(r"EE_PROF\(\d+\);", body)          # the profile mark moves to the wrapper
        if prof:
            body = body.replace(prof.group(0), "", 1)
        wrap = (f"int {name}(R5900 *c);   /* runtime/hle_game.c (tools/hle_patch.py) */\n"
                f"void {f}(R5900 *c) {{ {prof.group(0) + ' ' if prof else ''}if (!{name}(c)) {f}_gen(c); }}\n")
        src = src[:m.start()] + body + wrap + src[end:]
        n += 1
    if n:
        open(path, "w", encoding="utf-8", errors="surrogateescape").write(src)
        print(f"{path}: {n} patched")


def unpatch(src):
    """the text as emit_c.py wrote it (tools/narrowcheck tests the generated code)"""
    for a, old, new, decl in TEXT:
        src = src.replace(decl, "").replace(new, old)
    src = src.replace(TEXD, "")
    for o, w in TEXR:
        src = src.replace(w, o)
    for addr, name in NATIVE.items():
        f = f"f_{addr:08x}"
        m = re.search(rf"^int {name}\(R5900 \*c\);[^\n]*\nvoid {f}\(R5900 \*c\) \{{ (EE_PROF\(\d+\); )?[^\n]*\n", src, re.M)
        if m:
            src = src[:m.start()] + src[m.end():]
            src = re.sub(rf"^void {f}_gen\(R5900 \*c\) \{{\n  \n", f"void {f}(R5900 *c) {{\n  {(m.group(1) or '').strip()}\n", src, flags=re.M)
    return src


if __name__ == "__main__":
    text = "--native-only" not in sys.argv     # for out/, the plain form: only the native functions
    for p in sys.argv[1:]:
        if p != "--native-only":
            patch(p, text)
