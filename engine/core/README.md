# engine::core

Types, assert, log, memory (Arena, Pool, HandlePool), ListSpan, StringPool, FNV-1a hash.
Link with `target_link_libraries(app PRIVATE engine::core)`; include as `#include <core/<header>.h>`.
Everything is in `namespace core` except the `u8 .. f64` aliases.
Style: public data structs plus free functions; no exceptions; failures are return values (`nullptr`, `false`, null handle).

## types.h

`u8 u16 u32 u64`, `i8 i16 i32 i64`, `f32 f64` (global aliases).

## assert.h

```cpp
CORE_ASSERT(index < count);
CORE_ASSERT_MSG(ptr != nullptr, "texture must be loaded");
core::AssertHandler old = core::SetAssertHandler(MyHandler);  // MyHandler(expr, msg, file, line); returning continues
core::SetAssertHandler(nullptr);                              // back to log + abort
```

Active unless `NDEBUG`; force with `-DCORE_ASSERTS_ENABLED=0/1`.
When disabled the condition is not evaluated.

## log.h

```cpp
CORE_LOG_INFO("loaded %u nodes from %s", count, path);   // TRACE DEBUG INFO WARN ERROR
core::SetLogLevel(core::LogLevel::DEBUG);                  // default INFO
core::SetLogSink(MySink, &userData);                      // MySink(user, level, message); nullptr = stderr
```

The enum value is `LogLevel::ERR` (not `ERROR`, a `<windows.h>` macro).
Lines are cut at 1023 characters.

## arena.h

```cpp
core::Arena arena = core::ArenaCreate(1 << 20);           // heap block; ArenaFromBuffer(mem, size) wraps your memory
Node* nodes = core::ArenaAllocArray<Node>(arena, 100);   // zeroed, aligned; nullptr when full
void* raw = core::ArenaAlloc(arena, 64, 32);             // size, alignment (power of two)
char* name = core::ArenaCopyString(arena, text, length);
u64 mark = core::ArenaMark(arena);  /* scratch work */  core::ArenaRewind(arena, mark);
core::ArenaReset(arena);  core::ArenaDestroy(arena);
```

Never runs destructors: only trivially destructible types.

## pool.h

```cpp
core::Pool<Item> pool = core::PoolCreate<Item>(1024);
u32 i = core::PoolAlloc(pool);            // POOL_INVALID_INDEX when full; slot is Item{}
core::PoolAt(pool, i).value = 3;
core::PoolFree(pool, i);                  // false on double free / bad index
core::PoolDestroy(pool);
```

## handle_pool.h

```cpp
core::HandlePool<Node> pool = core::HandlePoolCreate<Node>(4096);
core::Handle<Node> h = core::HandleAlloc(pool, Node{ .id = 5 });   // null handle when full
if (Node* node = core::HandleGet(pool, h)) { /* valid */ }         // nullptr when stale or null
core::HandleFree(pool, h);                                         // bumps the generation: copies of h go stale
core::HandleIsNull(h);  core::HandleIsValid(pool, h);
```

`Handle<T>` is `{ u32 index; u32 generation; }`, 8 bytes, generation 0 is never issued (default handle = null).
Handles of different `T` do not convert.
Capacity is fixed at creation.

## list_span.h

```cpp
int Sum(core::ListSpan<int> values);
Sum({ 1, 2, 3 });  Sum(array);  Sum(std::span<const int>(vec));
```

`{ const T* data; u32 count; }` with `begin/end/operator[]/Empty`.
Use as a by-value parameter only: a span built from a braced list dangles after the call.
`std::span` stays the choice for stored ranges (style option ListSpan: both, to compare in use).

## string_pool.h

```cpp
core::StringPool pool = core::StringPoolCreate();
core::StringId id = core::StringIntern(pool, "Multiply");   // same text, same id; "" is id 0
std::string_view text = core::StringView(pool, id);        // or StringGet -> const char*
core::StringFind(pool, "Add");                              // id 0 if absent, never inserts
core::StringPoolDestroy(pool);
```

Pointers from `StringGet` are invalidated by the next `StringIntern`; keep ids.

## hash.h

```cpp
constexpr u32 h = core::Fnv1a32("Multiply");          // also Fnv1a64; string literal at compile time
u64 g = core::Fnv1a64(bytes, size);                    // raw bytes at run time, optional seed to chain
```

## Tests

`engine_core_tests` (CTest name the same): `hash`, `arena`, `pool`, `handle_pool`, `list_span`, `string_pool`, log and assert.
