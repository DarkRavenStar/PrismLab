// expect: meta::property at the end of struct A
//[[meta::struct]]
struct A
{
    int m_A;
    //[[meta::property[.Serialize = true]]]
};
