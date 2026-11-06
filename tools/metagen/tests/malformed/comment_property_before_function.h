// expect: meta::property must be followed by a data member, found a function
//[[meta::struct]]
struct A
{
    //[[meta::property[.Serialize = true]]]
    int Get() const { return 0; }
};
