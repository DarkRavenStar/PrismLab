// expect: found a preprocessor line
META_STRUCT()
#if 1
struct A { int m_A; };
#endif
