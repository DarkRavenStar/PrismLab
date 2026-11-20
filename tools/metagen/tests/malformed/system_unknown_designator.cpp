// expect: meta::system: unknown designator .Stages
//[[meta::system[.Stages = "Update"]]]
void MoveSystem(entities::Query<entities::Access<entities::Read<Position>>> positions);
