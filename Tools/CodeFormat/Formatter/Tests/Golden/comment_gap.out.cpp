struct Arena
{
    // trailing-comment-above measures the gap as written: one space (PrismLab) keeps this line at exactly 120 columns, so it stays.
    u8* m_Base = nullptr; // start of the block, heap or caller buffer; null for an arena that owns nothing start of the
    // Two spaces make the same line 121 columns: the comment moves above.
    // start of the block, heap or caller buffer; null for an arena that owns nothing start of the
    u8* m_Next = nullptr;
};
