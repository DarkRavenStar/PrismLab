// expect: aliases are not followed
using Movers = entities::Query<entities::Access<entities::Read<Position>>>;
//[[meta::system]]
void MoveSystem(Movers movers);
