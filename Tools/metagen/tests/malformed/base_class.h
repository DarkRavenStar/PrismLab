// expect: base classes are not supported
struct B { int m_X; };
META_STRUCT()
struct A : B { int m_A; };
