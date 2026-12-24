// expect: inside struct Outer
META_STRUCT()
struct Outer
{
    META_STRUCT()
    struct Inner { int m_A; };
    int m_B;
};
