// expect: meta::system on a function template
//[[meta::system]]
template <int L>
void LevelSystem(entities::Entity<entities::Access<entities::Read<Level<L>>>> entity);
