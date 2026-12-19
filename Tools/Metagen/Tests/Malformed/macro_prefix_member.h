// expect: 'GPU_ALIGN(...)' before a member of A
// expect: metagen cannot read macros
// expect: '__declspec(...)' before a member of A
META_STRUCT()
struct A
{
    GPU_ALIGN(16) f32 m_Tint = 0.0f;
    __declspec(align(16)) f32 m_Wide;
    GPU_ALIGN(16) f32* m_Pointer = nullptr;
    GPU_ALIGN(16) Vec4& m_Reference;
    f32 m_After = 1.0f;
};
