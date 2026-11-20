// expect: meta::system must be followed by a function returning void
//[[meta::system]]
int CountSystem(entities::Query<entities::Access<entities::Read<Position>>> positions);
