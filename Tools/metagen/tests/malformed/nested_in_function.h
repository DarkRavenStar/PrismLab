// expect: inside a type or function body
inline void F()
{
    META_STRUCT()
    struct Local { int m_A; };
}
