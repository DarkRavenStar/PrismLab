// expect: designator '.Skip = 1' takes true or false
// expect: designator '.Hlsl = 1' takes true or false
//[[meta::struct]]
struct A
{
	int m_A;
	//[[meta::property[.Skip = 1]]]
	int m_B;
};
//[[meta::struct[.Hlsl = 1]]]
struct B { int m_A; };
