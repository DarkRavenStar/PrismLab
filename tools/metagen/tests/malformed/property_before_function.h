// expect: META_PROPERTY must be followed by a data member, found a function
META_STRUCT()
struct A
{
    META_PROPERTY(min = 0)
    int Get() const { return 0; }
    int m_A;
};
