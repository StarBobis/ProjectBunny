# Resource Metadata

Resource metadata can be accessed using two operators:

- `@` returns a numeric identity for the underlying D3D11 resource.
- `->` retrieves resource attributes such as size and stride.

<a id="resource-identity"></a>

## Resource Identity (`@`)

Returns a numeric (floating point) identity value for the underlying D3D11 resource.
* Can be used with any `ResourceCopyTarget` entity, such as `@ResourceCustom` or `@vs-t0`.
* Returns `0` if no underlying D3D11 resource is available.

```ini
$resource_id_custom = @ResourceFoo
$resource_id_d3d11 = @vs-t0
```

The identity value is derived from the **C++ pointer** to the underlying D3D11 resource, not resource contents. It is a compact hash: collisions and reuse after destruction are possible. It is not a unique persistent ID or a replacement for a data hash.

> It's essentially a 30-bit hash of 48-bit virtual memory address (standard x86-64 processors typically don't use upper 16 bits). This allows the value to fit into INI variables, which use IEEE-754 floats, where upper 7 bits become the exponent, and lower 23 bits become the mantissa.

### Non-null Resource Check

Resource identity provides an efficient way to check for non-null resource:

```ini
if @ResourceFoo
    ; Do something
endif
```

This tests resource presence without comparing resource contents. No timing comparison is promised here.

## Resource Attributes (`->`)

Resource attributes can be accessed using the `->` syntax.

### `BindFlags`

Returns the numeric D3D11 bind flags. Custom resources expose their stored bind flags; pipeline targets use the underlying physical resource descriptor. Combine the result with [D3D11_BIND enum literals](../expressions/literals.md#d3d11_bind_flags-enum-literals). No resource or unavailable state yields `0`.

```ini
$is_shader_resource = ResourceFoo->BindFlags & D3D11_BIND_SHADER_RESOURCE
```

### `Array`

Returns the full array size of a 1D or 2D texture. The selected SRV array window does not change this value. Without a custom override, 3D textures and buffers return `NOT_A_TEXTURE` (`-4`).

### `Mips`

Returns the full mip count of a 1D, 2D or 3D texture, rather than the selected view's mip count. A buffer returns `NOT_A_TEXTURE` (`-4`).

For both `Array` and `Mips`, a custom resource's explicit override takes priority, including `0`. The default override `-1` requests actual resource metadata; an unavailable resource returns `RESOURCE_NOT_FOUND` (`-2`).

```ini
$array_size = ps-t0->Array
$mip_count = ResourceTexture->Mips
```

### `Format`

`Format` returns the numeric [DXGI format value](../expressions/literals.md#dxgi_format-enum-literals). Configured custom-resource overrides take priority over stored metadata; view format is preferred over the underlying texture format. Buffers can expose a typed view format or `DXGI_FORMAT_UNKNOWN`.

Named `DXGI_FORMAT_*` values can be used as numeric expression literals. An invalid format name is rejected rather than silently becoming `UNKNOWN`.

### `OriginalFormat`

`ResourceReference->OriginalFormat` (or the alias `ResourceReference->GetMatchFormat`) returns the numeric DXGI format declared by `original_format` in that custom resource's section (or `match_format` on a `[Filter*]` section). It describes a reference resource's expected format, rather than changing the allocation or reporting its current view format. The default is `-1`; an invalid format also leaves `-1`. Pipeline targets return `-1` for this getter. The declaration can be read before the custom resource has a native allocation.

```ini
[ResourceReference]
original_format = R8G8B8A8_UNORM
original_dhash = 0123456789abcdef

[Constants]
global $reference_format = -1

[CommandListReadReferenceMetadata]
$reference_format = ResourceReference->OriginalFormat
```

Both `original_format` and `original_dhash` are reference metadata. Their defaults are `-1` and `0`, respectively. `original_dhash` is parsed and stored as an exact 64-bit hexadecimal value; it does not pass through an INI float variable. Use up to 16 hexadecimal digits, without a `0x` prefix, for the full-width form. Invalid or overflowing complete literals use `0`.

Successful custom-to-custom `ref`, `copy` and `copy_desc` operations carry this pair with the selected source, including resource-pool elements. Pool templates and lazy elements copy the reference metadata. A successful capture from a pipeline slot supplies the defaults `-1`/`0`. Assigning `null`, clearing a resource or resetting its runtime allocation retains its existing reference metadata; these actions do not erase the declaration pair.

See [perceptual hashes](perceptual-hash.md) for comparing a texture against `original_dhash`. The hexadecimal value above is an example to replace with a hash captured for the intended reference image.

### `Width`

Returns the full texture resource's width in texels, rather than the width of the selected view mip or array slice. A configured custom width override may be returned before instantiation. Otherwise a buffer returns `NOT_A_TEXTURE` (`-4`), and an unavailable resource returns `-2`.

### `Height`

Returns the full texture resource's height in texels. Without an explicit custom height override, a texture1D reports `1`. As with width, a configured custom height override may be returned before instantiation; the selected view mip does not change the underlying resource extent.

```ini
$width = vs-t0->Width
$height = ResourceFoo->Height
if vs-t0->Format == DXGI_FORMAT_R8G8B8A8_UNORM
    ; Apply format-specific handling.
endif
```

### `Offset`

Returns the byte offset of the currently configured buffer region.

For constant buffers, index buffers, and vertex buffers, the offset is derived from the corresponding D3D11 region parameter:

* Constant buffers — `FirstConstant`, converted to bytes
* Index buffers — binding offset plus the active draw's first-index contribution
* Vertex buffers — binding offset plus the active draw's first-vertex contribution

Outside a draw command list, vertex and index buffers report the binding offset without a draw contribution.

```ini
$offset = vs-cb0->Offset
$offset = ib->Offset
$offset = vb0->Offset
```

### `Size`

Returns the buffer size in bytes. A constant-buffer slot reports its active window size; a custom resource can report its stored size metadata. Offset queries currently apply to VB, IB and CB slots; do not assume every custom resource exposes a meaningful `Offset`.

```ini
$size = ResourceFoo->Size
```

### `Stride`

Returns the resource stride in bytes.

```ini
$stride = ResourceFoo->Stride
```

### `SourceStride`

Returns the stride of the source resource used to populate the target **custom** resource.

```ini
[ResourceBar]
type = Buffer
stride = 42
filename = Bar.buf

[PoolFoo]
pool_size = 2
type = Buffer
format = R32_FLOAT

[CommandListStrideExample]
PoolFoo[0] = copy ResourceBar

$bar_stride = PoolFoo[0]->SourceStride ; 42
$foo_stride = PoolFoo[0]->Stride       ; 4
```

Pipeline slots, such as `vb0`, are not supported by `SourceStride`.

### `TOCandidate`

`Target->TOCandidate` returns `1` if the resolved resource currently matches any fuzzy `[TextureOverride*]` candidate (or `0` otherwise), enabling fast short-circuit checks before running full `CheckTextureOverride` logic. It is supported on pipeline slots, `this`, custom resources, and `[Filter*]` targets.

### `[Filter*]` Metadata (`Confidence`, `@Filter`)

On a `[Filter*]` section, `@FilterName` returns a compact numeric identity for the active (resolved) filter target, `FilterName->Confidence` returns its configured `match_confidence` threshold (default `0.75`), and `FilterName->Format` / `FilterName->OriginalFormat` / `FilterName->GetMatchFormat` return its configured `match_format` DXGI enum value (or `-1` if unset). See [Perceptual Texture Hashes](perceptual-hash.md#filter-texture-filter-sections).

### Performance

Some custom-resource attributes use metadata stored directly with the custom resource.

```ini
ResourceFoo->Size
```

Pipeline-slot attributes may require querying the underlying D3D11 resource.

```ini
vb0->Size
```

No access-time measurements are supplied for this build.

### Error Values

Attribute getters return the following values when data retrieval fails:

| Value   | Meaning                                                   |
| ------- | --------------------------------------------------------- |
| `-1.0f` | `UNKNOWN` — all data sources returned `0`                 |
| `-2.0f` | `RESOURCE_NOT_FOUND` — no buffer was found for the target |
| `-3.0f` | `NOT_A_BUFFER` — the target is not a D3D11 buffer         |
| `-4.0f` | `NOT_A_TEXTURE` — a width/height query reached a non-texture resource |

## Content hashes

### `HashRegion(byte_offset, byte_size)`

Hashes buffer bytes with CRC32C and returns a compact 30-bit float encoding. Offset is in **bytes relative to the target's current region**, unlike the absolute backing-buffer offset used by `Region`. Arguments must be finite, nonnegative for offset and positive for size; the starting byte must be available in the cached/readback data. A size extending past that snapshot is truncated to its remaining bytes. Missing resources return `-2`, non-buffers `-3`, and unavailable/invalid hash data `-1`. Hashes can collide; equal hashes do not prove equal content.

### `SpatialHash(x, y, z, cell_size)`

Reads three finite float32 coordinates at the specified **float element indices** relative to the current region, then quantizes them using a finite positive cell size. For consecutive floats, use `0, 1, 2`; each index is converted to four bytes internally, and the region's byte base is added once. Division uses float arithmetic before flooring, matching upstream cell boundaries. The packed spatial key wraps on a 4096 × 256 × 4096 cell grid; different positions can share a key. A packed zero cell is valid. Missing/non-buffer/unavailable results follow the error values above.

These operations require available CPU-side buffer tracking/cache data. Select the needed buffer types in `[Rendering]`:

```ini
[Rendering]
cache_resource_data = constant_buffer
```

The selection accepts `none`, `all` (supported VB/IB/CB buffers), or a space-separated combination of `vertex_buffer`, `index_buffer` and `constant_buffer`. The default is `none`; `track_region_hashes = 1` additionally enables all three types for compatibility. Unsupported or disabled native-buffer capture returns the documented error result rather than promising a hash.

Selected types capture supported Map/Unmap writes. UpdateSubresource and GPU writes invalidate cached data rather than guaranteeing an immediately refreshed CPU snapshot; a later cache miss can require synchronous GPU readback. Mode selection alone does not prove freshness. Custom-resource hashes use tracked data captured through supported ref/copy paths; an arbitrary file-backed custom resource does not acquire a snapshot merely by enabling the option. Validate the actual update path. Do not assume these getters are free or collision-free object identifiers. See [per-object state](../examples/per-object-state.md) and [GPU readback](../examples/gpu-readback.md).
