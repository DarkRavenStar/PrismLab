// expect: conditional members cannot be reflected
META_STRUCT()
struct A
{
#ifdef DEBUG
    int m_Debug;
#endif
    int m_A;
};
