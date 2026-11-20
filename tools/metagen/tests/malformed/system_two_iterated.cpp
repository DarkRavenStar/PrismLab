// expect: a system iterates at most one
//[[meta::system]]
void PairSystem(entities::Entity<entities::Access<entities::Read<Position>>> a, entities::ArchetypeView<entities::Access<entities::Read<Velocity>>> b);
