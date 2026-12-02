import struct


def check_key_present_pool(call, work, ini, base_config, cs_hash, read_published_bytes, original):
    """Read three RGBA states from a real dispatch after Key and Present callbacks."""
    shader = work / "cpu-pool-sample.hlsl"
    shader.write_text("Texture2D<float4> tex:register(t7);RWByteAddressBuffer dst:register(u0);"
                      "[numthreads(1,1,1)] void main(){dst.Store4(0,(uint4)round(255*tex.Load(int3(0,0,0))));}",
                      encoding="ascii")
    shared = (base_config + f"\n[ShaderOverridePoolCallbackRead]\nhash={int(cs_hash, 16):016x}\n"
              "if thread_group_count_y == 1\nrun=CustomShaderPoolCallbackRead\nhandling=skip\nendif\n"
              "[CustomShaderPoolCallbackRead]\ncs=cpu-pool-sample.hlsl\ncs-t7=ResourceSelected\ndispatch=1,1,1\n"
              "[ResourceSelected]\nfilename=black.dds\n[ResourcePaint]\nfilename=white.dds\n"
              "[PoolPaint]\npool_size=2\nfilename=black.dds\n")

    def expect(rgba):
        dest = work / "dispatch-cbv-restore.bin"
        dest.unlink(missing_ok=True)
        (work / "dispatch-cbv-restore").touch()
        data = read_published_bytes(dest)
        expected = struct.pack("<4I", *rgba) + bytes(32) + original
        if data != expected:
            raise AssertionError(("Key/Present pool selection and restored caller", data.hex(), expected.hex()))

    def load(mode, suffix):
        ini.write_text(shared + f"pool_index_type={mode}\n" + suffix, encoding="utf-8")
        call("reload")

    try:
        for mode, write, read, clear in (("ring", "-1.9", "3", "1"), ("fifo", "7.5", "7.5", "7.5")):
            load(mode, "[KeyCallbackPaint]\nkey=F22\ntype=hold\nrun=CommandListChoose\n[CommandListChoose]\n"
                 f"local $i={write}\nPoolPaint[$i]=ref ResourcePaint\nResourceSelected=ref PoolPaint[{read}]\n"
                 f"post local $j={clear}\npost PoolPaint[$j]=null unless_null\npost ResourceSelected=ref PoolPaint[{read}]\n")
            expect((0, 0, 0, 255))
            key = next(row["id"] for row in call("hotkeys")["mod"]["items"] if "callbackpaint" in row["id"].lower())
            call("hotkey", action=key, phase="press")
            expect((255, 255, 255, 255))
            call("hotkey", action=key, phase="release")
            expect((0, 0, 0, 0))
            load(mode, "[Present]\npost run=CommandListChoose\n[CommandListChoose]\n"
                 f"post local $i={read}\npost PoolPaint[$i]=ref ResourcePaint\npost ResourceSelected=ref PoolPaint[{write}]\n")
            # The first Dispatch after F10 can precede the first post-Present callback.
            call("hotkeys")
            expect((255, 255, 255, 255))
    finally:
        ini.write_text(base_config, encoding="utf-8")
        call("reload")
