"""从已下载的原 Mod 生成 DX12 配置需要的本地资源。"""
import argparse
from hashlib import sha256
from pathlib import Path
import re
from struct import iter_unpack, pack


def indices(path):
    return [value for value, in iter_unpack("<I", path.read_bytes())]


def encode_indices(values):
    return pack(f"<{len(values)}H", *values)


def build_indices(meshes):
    body = indices(meshes / "LOD0.31c1e79c-50724-0-Index.buf")
    suit = ((15342, 24480), (4047, 39822))
    leotard = ((4047, 39822), (4047, 43869), (8910, 47916))
    low = ((2016, 56826), (2796, 58842))
    high = ((2016, 65697), (2796, 67713))
    for name, outfit, heel, shoe, expected in (
        ("default", suit, low, (2043, 61638), 50724),
        ("high-heel", suit, high, (2043, 70509), 50724),
        ("leotard", leotard, low, (2016, 63681), 48312),
        ("leotard-high-heel", leotard, high, (2016, 72552), 48312),
    ):
        spans = ((540, 15864),) + outfit + heel + (shoe, (8076, 16404), (15864, 0))
        values = [index for count, start in spans for index in body[start:start + count]]
        if len(values) != expected or max(values) >= 17504:
            raise ValueError(f"主体索引尺寸或范围异常：{name}")
        yield f"LOD0.31c1e79c-{name}-Index.buf", encode_indices(values)

    prefix = "LOD0.e12e13f8-"
    hair = indices(meshes / f"{prefix}33363-0-Index.buf")
    hair.extend(indices(meshes / f"{prefix}7044-33363-Index.buf"))
    yield f"{prefix}40407-0-Index-merged.buf", encode_indices(hair)
    for name in ("LOD0.4b55e749-4908-0-Index.buf", "LOD0.deeb209c-19665-0-Index.buf"):
        yield name, encode_indices(indices(meshes / name))


def prepare(original, output):
    package = Path(__file__).resolve().parent
    ini = (package / "port.ini").read_bytes()
    meshes, textures = original / "Meshes", original / "Textures"
    index_buffers = dict(build_indices(meshes))
    expected = {}
    for line in (package / "资源校验.tsv").read_text(encoding="utf-8-sig").splitlines()[1:]:
        name, size, digest = line.split("\t")
        expected[name] = (int(size), digest)

    resources = set(re.findall(r"(?m)^filename\s*=\s*([^\r\n]+)", ini.decode("utf-8")))
    if set(expected) != resources | {"port.ini"}:
        raise ValueError("配置引用和校验清单不一致")
    files = {"port.ini": ini}
    for resource in sorted(resources):
        folder, name = resource.split("/")
        if folder == "PortTextures":
            files[resource] = (textures / name).read_bytes()
        elif name in index_buffers:
            files[resource] = index_buffers[name]
        else:
            files[resource] = (meshes / name).read_bytes()

    for name, data in files.items():
        if expected[name] != (len(data), sha256(data).hexdigest().upper()):
            raise ValueError(f"文件与验收版本不符：{name}")
    output.mkdir(parents=True, exist_ok=True)
    if any(output.iterdir()):
        raise ValueError("请选择空目录保存生成的文件")
    for name, data in files.items():
        destination = output / name
        destination.parent.mkdir(exist_ok=True)
        destination.write_bytes(data)
    print(f"已生成并校验 {len(files)} 个文件")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original", type=Path, help="包含 Meshes 和 Textures 的原 Mod 目录")
    parser.add_argument("output", type=Path, help="用于存放结果的空目录")
    args = parser.parse_args()
    prepare(args.original, args.output)
