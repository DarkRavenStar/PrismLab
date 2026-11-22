// expect: unbalanced ']' in a member of m
// Found by the fuzz test (TestFuzz) after a rename changed its seed text: a `]` without `[` used to throw.
namespace n{META_STRUCT("")struct m{]}
