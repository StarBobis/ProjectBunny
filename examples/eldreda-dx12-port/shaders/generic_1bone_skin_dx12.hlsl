struct Bone {
    float4 c0;
    float4 c1;
    float4 c2;
    float4 c3;
};
struct Vertex {
    float3 position;
    float3 normal;
    float4 tangent;
};
StructuredBuffer<Vertex> SourceVertices : register(t0);
StructuredBuffer<uint> BoneIndices : register(t1);
StructuredBuffer<Bone> Palette : register(t2);
RWStructuredBuffer<Vertex> Output : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 thread : SV_DispatchThreadID) {
    uint count, stride;
    SourceVertices.GetDimensions(count, stride);
    uint i = thread.x;
    if (i >= count) return;

    uint paletteCount, paletteStride;
    Palette.GetDimensions(paletteCount, paletteStride);
    uint boneIndex = BoneIndices[i];
    if (boneIndex >= paletteCount) boneIndex = 0;

    Vertex source = SourceVertices[i];
    Bone bone = Palette[boneIndex];
    float3x3 rows = transpose(float3x3(bone.c0.xyz, bone.c1.xyz, bone.c2.xyz));
    Vertex result;
    result.position = mul(rows, source.position) + bone.c3.xyz;
    result.normal = mul(rows, source.normal);
    result.tangent = float4(mul(rows, source.tangent.xyz), source.tangent.w);
    Output[i] = result;
}
