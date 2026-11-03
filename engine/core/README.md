# engine::core

Types, assert, log, memory (Arena, Pool, HandlePool), ListSpan, StringPool, FNV-1a hash.
Link with `target_link_libraries(app PRIVATE engine::core)`; include as `#include <core/<header>.h>`.
Everything is in `namespace core` except the `u8 .. f64` aliases.
Style: public data structs plus free functions; no exceptions; failures are return values (`nullptr`, `false`, null handle).

## types.h

`u8 u16 u32 u64`, `i8 i16 i32 i64`, `f32 f64` (global aliases).

## Assert.h

```cpp
CORE_ASSERT(index < count);
CORE_ASSERT_MESSAGE(ptr != nullptr, "texture must be loaded");
core::AssertHandler old = core::SetAssertHandler(MyHandler);  // MyHandler(expr, msg, file, line); returning continues
core::SetAssertHandler(nullptr);                              // back to log + abort
```

Active unless `NDEBUG`; force with `-DCORE_ASSERTS_ENABLED=0/1`.
When disabled the condition is not evaluated.

## Log.h

```cpp
CORE_LOG_INFO("loaded %u nodes from %s", count, path);   // TRACE DEBUG INFO WARN ERROR
core::SetMinimumLogLevel(core::LogLevel::DEBUG);                  // default INFO
core::SetLogSink(MySink, &userData);                      // MySink(user, level, message); nullptr = stderr
```

The enum value is `LogLevel::ERR` (not `ERROR`, a `<windows.h>` macro).
Lines are cut at 1023 characters.

## Arena.h

```cpp
core::Arena arena = core::CreateArena(1 << 20);           // heap block; CreateArenaFromBuffer(mem, size) wraps your memory
Node* nodes = core::AllocateArrayFromArena<Node>(arena, 100);   // zeroed, aligned; nullptr when full
void* raw = core::AllocateFromArena(arena, 64, 32);             // size, alignment (power of two)
char* name = core::CopyStringToArena(arena, text, length);
u64 mark = core::GetArenaMark(arena);  /* scratch work */  core::RewindArena(arena, mark);
core::ResetArena(arena);  core::DestroyArena(arena);
```

Never runs destructors: only trivially destructible types.

## Pool.h

```cpp
core::Pool<Item> pool = core::CreatePool<Item>(1024);
u32 i = core::AllocatePoolSlot(pool);            // INVALID_POOL_INDEX when full; slot is Item{}
core::GetPoolItem(pool, i).value = 3;
core::FreePoolSlot(pool, i);                  // false on double free / bad index
core::DestroyPool(pool);
```

## HandlePool.h

```cpp
core::HandlePool<Node> pool = core::CreateHandlePool<Node>(4096);
core::Handle<Node> h = core::AllocateHandle(pool, Node{ .id = 5 });   // null handle when full
if (Node* node = core::FindHandlePoolItem(pool, h)) { /* valid */ }         // nullptr when stale or null
core::FreeHandle(pool, h);                                         // bumps the generation: copies of h go stale
core::IsInvalidHandle(h);  core::IsHandleValid(pool, h);
```

`Handle<T>` is `{ u32 index; u32 generation; }`, 8 bytes, generation 0 is never issued (default handle = null).
Handles of different `T` do not convert.
Capacity is fixed at creation.

## ListSpan.h

```cpp
int Sum(core::ListSpan<int> values);
Sum({ 1, 2, 3 });  Sum(array);  Sum(std::span<const int>(vec));
```

`{ const T* data; u32 count; }` with `begin/end/operator[]/Empty`.
Use as a by-value parameter only: a span built from a braced list dangles after the call.
`std::span` stays the choice for stored ranges (style option ListSpan: both, to compare in use).

## StringPool.h

```cpp
core::StringPool pool = core::CreateStringPool();
core::StringId id = core::InternString(pool, "Multiply");   // same text, same id; "" is id 0
std::string_view text = core::GetStringView(pool, id);        // or GetString -> const char*
core::FindString(pool, "Add");                              // id 0 if absent, never inserts
core::DestroyStringPool(pool);
```

Pointers from `GetString` are invalidated by the next `InternString`; keep ids.

## Hash.h

```cpp
constexpr u32 h = core::Fnv1a32("Multiply");          // also Fnv1a64; string literal at compile time
u64 g = core::Fnv1a64(bytes, size);                    // raw bytes at run time, optional seed to chain
```

## Tests

`engine_core_tests` (CTest name the same): `hash`, `arena`, `pool`, `handle_pool`, `list_span`, `string_pool`, log and assert.
