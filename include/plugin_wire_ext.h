#ifndef IVPLUGIN_WIRE_EXT_H
#define IVPLUGIN_WIRE_EXT_H

// Compatibility shim.
//
// The negotiated transport bits (streamed outputs, shared arena, ATTACH) are
// protocol, not client behaviour, so they are defined once in the contract:
// imageplugin/wire_ext.h. This header only re-exports them for sources that
// still include "plugin_wire_ext.h"; new code should include
// <imageplugin/wire_ext.h> directly.
//
// The arena allocator that used to live here (ivp_host_arena_alloc /
// ivp_host_arena_free) is host runtime API and is now declared by
// imageplugin_client.h.

#include <imageplugin/wire_ext.h>

#endif // IVPLUGIN_WIRE_EXT_H