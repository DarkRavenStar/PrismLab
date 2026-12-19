// expect: anonymous union in A
// expect: anonymous struct in A
META_STRUCT()
struct A
{
    union { f32 m_X; u32 m_Bits; };
    struct { f32 m_Y; };
    union alignas(16) { f32 m_Z; };
    f32 m_After = 1.0f;
};
