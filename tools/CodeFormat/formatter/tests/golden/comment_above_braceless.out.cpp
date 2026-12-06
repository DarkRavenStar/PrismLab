void Run()
{
    if (ready)
        value = Compute(first, second);  // computed once up front for the whole run, far past the limit
    for (int i = 0; i < count; ++i)
        total += Compute(i, second);  // another over long trailing comment on a braceless loop body
    if (other)
        Call();
    else
        value = Compute(first, second);  // an else body with an over long trailing comment, too
    if (ready)
    {
        // inside braces the comment moves above its statement
        value = Compute(first, second);
    }
    // a plain statement still moves above
    value = Compute(first, second);
}
