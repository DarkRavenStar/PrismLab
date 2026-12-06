// expect: templates cannot be reflected
META_STRUCT()
template <typename T>
struct Box { T m_Value; };
