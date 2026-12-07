// expect: unbalanced ']' in a member of m
// A case of the kind the fuzz test (TestFuzz) makes: a `]` without `[` is reported as an error and must not throw.
namespace n{META_STRUCT("")struct m{]}
