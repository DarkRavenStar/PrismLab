u32 F(const NodeTable& nodes, u32 id)
{
    if (nodes.m_Kinds.empty())
    {
        return 0;
    }

    if (id >= nodes.m_Kinds.size())
    {
        return 0;
    }
    else
    {
        id = 1;
    }

    for (u32 k : nodes.m_Kinds)
    {
        id += k;
    }  // trailing comment

    while (id > 10)
    {
        id -= 10;
    }

    if (id == 3)
    {
        id = 4;
    }

    // comment about the next statement
    switch (id)
    {
        case 1:
        {
            break;
        }
        case 2:
        {
            break;
        }
        default:
        {
            break;
        }
    }

    do
    {
        id++;
    } while (id < 5);
    auto fn = [&]()
    {
        return id;
    };
    if (id)
    {
        return 1;
    }

    return fn();
}
