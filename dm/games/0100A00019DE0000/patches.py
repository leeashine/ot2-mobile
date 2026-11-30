# Hades II (0100A00019DE0000): the rewriter's patches of this game's own builds. dm/tools/patch_nso.py loads every profile's patches.py and applies those of a module's NSO build ID;
# FRAME_STEP as described there ("Registered patches"). Patches of Nintendo SDK module builds are in dm/tools/sdk_patches.py
from nso_asm import ADRP, B


# Hades II 1.0.137848 (v589824) initializes the app, window, swapchain, screen-sized targets and HUD at one packed 1280x720 constant. The constant is the only such instruction
# pair in main and follows the function's one nn::vi::CreateLayer call (main+0x2a604c). At the fixed site below, no branch lands on the second instruction and the containing function
# uses none of x16, x17 or v16-v18. The build ID and original instruction assertion keep this fixed-offset port limited to the checked build. The local rewriter has FRAME_STEP but
# not upstream's import-anchored MATCH_FRAME_STEP contract, so other builds deliberately get no stub.
#
# The stub reads DM_RENDER_SCALE from state +0x10 and rounds each side to a multiple of four. The launcher's supported 0.5..1.0 range therefore gives integral 64x36-pixel steps.
# A zero state value or the default 1.0 executes the original instructions, preserving the game's 1280x720 render size. It does not change the game's frame step.
def render_scale(ctx):
    here, emit, fs_site, fs_put = ctx.here, ctx.emit, ctx.site, ctx.put
    site = 0x2a6080
    fs_site(site, '08a080d2085ac0f2')   # mov x8,#0x500; movk x8,#0x2d0,lsl #32: 1280 | 720 << 32
    start = here(); emit(ADRP(16, here(), ctx.state))
    for w in (0xbd401210,   # ldr s16,[x16,#0x10]      render scale
              0x1e2e1011,   # fmov s17,#1.0
              0x1e312200,   # fcmp s16,s17
              0x540001e0,   # b.eq orig                1.0: the game's size
              0x1e202208,   # fcmp s16,#0.0
              0x540001ad,   # b.le orig                no scale written
              0x52802811,   # mov w17,#320
              0x1e220231,   # scvtf s17,w17
              0x1e300a31,   # fmul s17,s17,s16
              0x1e200231,   # fcvtns w17,s17           width / 4
              0x52801690,   # mov w16,#180
              0x1e220212,   # scvtf s18,w16
              0x1e300a52,   # fmul s18,s18,s16
              0x1e200250,   # fcvtns w16,s18           height / 4
              0x531e7631,   # lsl w17,w17,#2
              0x531e7610,   # lsl w16,w16,#2
              0xaa108228):  # orr x8,x17,x16,lsl #32   width | height << 32
        emit(w)
    emit(B(here(), site + 8))
    emit(0xd280a008); emit(0xf2c05a08); emit(B(here(), site + 8))   # orig: packed 1280x720; back
    fs_put(site, [B(site, start)], 'render size: 1280x720 times the host render scale (state +0x10; 1.0 = original)')
    ctx.render_scale = 1


FRAME_STEP = {'8ce1ac48e9fa74479051f3520e632df4': render_scale}
