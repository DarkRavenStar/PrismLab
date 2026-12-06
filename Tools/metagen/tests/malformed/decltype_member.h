// expect: decltype members cannot be reflected
META_STRUCT()
struct A { decltype(1.0f) m_Deduced = 0.0f; };
