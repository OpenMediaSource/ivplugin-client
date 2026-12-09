# ivplugin-client

Client library for the out-of-process image plugin host defined by
[image-plugin-sdk](https://github.com/OpenMediaSource/image-plugin-sdk).

It is the half that lives inside the application: it discovers a plugin module
and the sandbox executable, spawns the sandbox lazily, speaks the framed
protocol over its stdin/stdout and exposes typed operations. It knows nothing
about a particular application, image format library or GUI toolkit, so a viewer,
a CLI or a batch service can link it as is.

```text
+------------------+   frames over stdin/stdout   +----------------+   C ABI   +-------------+
| your application | <--------------------------> | ivplugin-host  | <-------> | plugin.dll  |
| (this library)   |                              | (sandbox)      |           | (.so/.dll)  |
+------------------+                              +----------------+           +-------------+
```

The sandbox executable and the transfer benchmark live in the separate
[ivplugin-host](https://github.com/OpenMediaSource/ivplugin-host) repository. This
repository ships no executable.

## Layout

```
include/imageplugin_client.h   ImagePluginClient, PluginRegistry, op parameter
                               structs, arena allocator (ivp_host_arena_*)
include/plugin_format.h        IVP_FORMAT_* rules for the format-convert op
include/plugin_wire_ext.h      Compatibility shim: re-exports the SDK's
                               <imageplugin/wire_ext.h>
include/ivplugin_log.h         LOGI/LOGE shim: consumer log.h or stderr
src/imageplugin_host.cpp       host.h implementation: process, pipes, arena, framing
src/imageplugin_client.cpp     High-level client on top of it
tests/client_smoke.cpp         Links the library and checks a clean failure path
```

One CMake target, plus an alias:

| Target | Type | Notes |
|--------|------|-------|
| `imageplugin_runtime` | static lib | Public headers, `ImagePluginSdk` transitive |
| `ivplugin::client` | alias | Same target under a namespaced name |

## Build

```bash
git submodule update --init --recursive

cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# single-config generators
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Options: `IVPLUGIN_SDK_DIR` (SDK checkout, defaults to `./image-plugin-sdk`) and
`IVPLUGIN_BUILD_TESTS` (`ON`).

## Consuming

```cmake
add_subdirectory(third_party/ivplugin-client)
target_link_libraries(MyApp PRIVATE imageplugin_runtime)

# Route LOGI/LOGE into the application's own logger, e.g. a file sink:
target_compile_definitions(imageplugin_runtime PRIVATE IVPLUGIN_USE_EXTERNAL_LOG)
target_include_directories(imageplugin_runtime PRIVATE <path-to-log-h>)
```

Without `IVPLUGIN_USE_EXTERNAL_LOG` the library writes to stderr, which is what a
standalone tool or a test wants.

At runtime the library looks for two files:

1. sandbox: `IMAGEVIEWER_PLUGIN_SANDBOX`, otherwise `ivplugin-host[.exe]` next to
   the application binary;
2. plugin: `IMAGEVIEWER_PLUGIN_DLL`, otherwise `IMAGEVIEWER_PLUGIN_DIR`, otherwise
   `plugins/imagegl/`, `plugins/` and the application directory.

Both must exist; otherwise `Initialize()` returns false and `LastError()` carries
the reason (and the searched paths are logged). Nothing throws.

## API

```cpp
using namespace Application::Plugins;

ImagePluginClient& client = GetImagePluginClient();
if (!client.Initialize())            // spawn the sandbox, HELLO handshake
    return client.LastError();

if (client.HasOp(IVP_OP_SCALE))      // capabilities reported by the plugin
    client.Scale(rgba, w, h, out, w * 2, h * 2, ScaleParams{}, error);
```

Operations: `Scale`, `Restore`, `Denoise`, `Deblur`, `Postprocess`, `Watermark`,
`Sdr2Hdr`, `Hdr2Sdr`, `FormatConvert`. Invokes are serialized internally;
`CancelCurrent()` may be called from another thread while one is blocked.

`AllocateArena` / `ReleaseArena` hand out pixels inside a shared arena mapped by
the sandbox: the plugin reads and writes that memory directly, so the pixels
never cross a pipe. It returns `nullptr` when the arena is unavailable (Linux, an
older sandbox, or `IMAGEVIEWER_PLUGIN_ARENA_MB=0`) and the caller falls back to
ordinary buffers. `IMAGEVIEWER_PLUGIN_ARENA_MB` sizes the arena.

`PluginRegistry` publishes one entry per plugin for UI consumption (id, name,
version, path, capabilities, failure reason, reload callback). It is optional:
a headless consumer can ignore it.

## Wire extensions

The negotiated transport bits live in the contract now:
`<imageplugin/wire_ext.h>` (SDK 1.1.0). This repository re-exports them through
`plugin_wire_ext.h` for older sources; new code should include the SDK header.

| Flag | Direction | Meaning |
|------|-----------|---------|
| `IVP_BUFFER_FLAG_OMIT_DATA` | client -> sandbox | Output descriptor arrives without capacity bytes; the sandbox allocates locally and streams pixels back |
| `IVP_ACK_FLAG_STREAM_OUTPUTS` | sandbox -> client | Sandbox understands `OMIT_DATA` |
| `IVP_BUFFER_FLAG_SHARED` | client -> sandbox | Pixels live in the shared arena at `desc.offset`; nothing travels on the wire |
| `IVP_ACK_FLAG_SHARED_ARENA` | sandbox -> client | Sandbox can map the arena section |
| `IVP_MSG_ATTACH` | client -> sandbox | Map this section once, before the first `INVOKE` |

Handing regions out of the mapped section is host runtime behaviour, not
protocol: `ivp_host_arena_alloc` / `ivp_host_arena_free` are declared by
`imageplugin_client.h`.

## Compatibility

- This library and the `ivplugin-host` sandbox are two halves of one protocol.
  They are developed together; an extension is only active when the sandbox
  advertises the matching `HELLO_ACK` bit, so an older sandbox silently keeps the
  previous transport instead of failing.
- Wire structs are fixed-width, `struct_size`-versioned and append-only.
- The protocol version, the plugin ABI and the extension bits come from
  image-plugin-sdk; do not fork them here. Additive behaviour belongs in
  `<imageplugin/wire_ext.h>` and is negotiated, never assumed.
- Neither half includes the other repository: the sandbox compiles against the
  SDK alone.
- The sandbox reserves stdout for protocol bytes; diagnostics go to stderr.

## License

MIT — see `LICENSE`.