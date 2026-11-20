// expect: need .AccessStruct = true
//[[meta::system[.Read = { Position }]]]
void DriftSystem(entities::Entity<entities::Access<entities::Read<Position>>> entity)
{
}
