struct Arena
{
    // start of the block, which may be a heap block or a caller buffer
    u8* m_Base = nullptr;
    u8* m_Next = nullptr;  // short
    // start of the block, which may be a heap block or a caller buffer
    u8* m_VeryLongMemberNameForTheArena = nullptr;
};

void Run()
{
    // computed once up front for the whole run
    const int value = ComputeTheValue(first, second);
    const int small = 1;  // fits
    auto s = "héllo wörld ünïcödé";  // é comment é éé
    // a comment line alone stays where it is, even when it is much longer than the limit allows
    const int total = Add(first, second); /* block comments stay */ // and this one is long enough to count
    const std::vector<int> items =
        { 1, 2 };  // a braced list is not joined by this pass, so it stays
    Call(first,  // an inner comment keeps the statement as it is, however long it becomes
         second);
}
