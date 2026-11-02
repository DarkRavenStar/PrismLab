// meta_tags.h - fixture: the meta structs behind //[[meta::tag[...]]] comments.
#pragma once

namespace meta
{
    struct Property
    {
        bool EditorOnly = false;
        bool Serialize = false;
        const char* DebugName = "";
    };
}
