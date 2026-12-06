// expect: template type 'std::map<int, int>'
#include <map>
META_STRUCT()
struct A { std::map<int, int> m_Map; };
