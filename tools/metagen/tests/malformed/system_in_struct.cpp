// expect: meta::system inside a type or function body
struct Holder
{
    //[[meta::system]]
    static void MoveSystem(entities::Query<entities::Access<entities::Read<Position>>> positions);
};
