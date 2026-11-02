// engine/reflect/tests/reflect_tests.cpp
// Reflection tests, compiled twice: once against the table variant, once against the template variant of the same
// generated input (REFLECT_TEST_VARIANT says which). Registry, field iteration, lookups, attributes, .meta records,
// JSON round trips of nested structs, enums, arrays and vectors, malformed JSON.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ostream> // doctest prints std::string_view operands through std::ostream; MSVC needs the complete type

#include <reflect/json.h>
#include <reflect/reflect.h>
#include <doctest/doctest.h>

#include "extra/reflect_test_types.h"
#include "reflect_test_types.h"

REFLECT_DECLARE_MODULE(REFLECT_TEST_MODULE);

namespace
{
reflect::Registry& TestRegistry()
{
    static reflect::Registry registry = []
    {
        reflect::Registry r = reflect::MakeRegistry();
        REFLECT_MODULE_FUNCTION(REFLECT_TEST_MODULE)(r);
        return r;
    }();
    return registry;
}

bool Finalized()
{
    std::string errors;
    const bool ok = reflect::Finalize(TestRegistry(), &errors);
    if (!ok)
    {
        std::fprintf(stderr, "Finalize errors (%s):\n%s", REFLECT_TEST_VARIANT, errors.c_str());
    }
    return ok;
}

rt::scene::Node MakeNode(int seed)
{
    rt::scene::Node n;
    n.m_Name = "node \"" + std::to_string(seed) + "\"\n\ttab \\ slash";
    n.m_Transform.m_Scale = 0.1f * static_cast<f32>(seed + 1);
    n.m_Transform.m_Position = { 1.5f, -2.25f, 1e-7f };
    n.m_Transform.m_Bounds[1] = { 3.0f, 4.0f, 5.0f };
    n.m_Transform.m_Channel = rt::Channel::BLUE;
    n.m_Transform.m_Offset = rt::Offset::BACK;
    n.m_Transform.m_CacheKey = 99;
    n.m_Weights[2] = 200;
    n.m_Ids = { -1, 0, 2147483647 };
    n.m_Points = { { 1, 2, 3 }, { 4, 5, 6 } };
    n.m_Channels = { rt::Channel::GREEN, rt::Channel::RED };
    n.m_Visible = false;
    n.m_Big = -9007199254740993LL;
    n.m_Huge = 18446744073709551615ULL;
    n.m_Precise = 0.1 + 0.2;
    n.m_Tiny = -128;
    n.m_Short = 65535;
    return n;
}

bool SameVec(const rt::Vec3& a, const rt::Vec3& b)
{
    return a.m_X == b.m_X && a.m_Y == b.m_Y && a.m_Z == b.m_Z;
}

bool SameNode(const rt::scene::Node& a, const rt::scene::Node& b)
{
    return a.m_Name == b.m_Name && a.m_Transform.m_Scale == b.m_Transform.m_Scale &&
           SameVec(a.m_Transform.m_Position, b.m_Transform.m_Position) &&
           SameVec(a.m_Transform.m_Bounds[1], b.m_Transform.m_Bounds[1]) &&
           a.m_Transform.m_Channel == b.m_Transform.m_Channel && a.m_Transform.m_Offset == b.m_Transform.m_Offset &&
           std::memcmp(a.m_Weights, b.m_Weights, sizeof(a.m_Weights)) == 0 && a.m_Ids == b.m_Ids &&
           a.m_Points.size() == b.m_Points.size() && (a.m_Points.empty() || SameVec(a.m_Points[1], b.m_Points[1])) &&
           a.m_Channels == b.m_Channels && a.m_Visible == b.m_Visible && a.m_Big == b.m_Big && a.m_Huge == b.m_Huge &&
           a.m_Precise == b.m_Precise && a.m_Tiny == b.m_Tiny && a.m_Short == b.m_Short;
}
} // namespace

TEST_CASE("RegistryFinalizes")
{
    REQUIRE(Finalized());
    CHECK(reflect::FindType(TestRegistry(), "rt::scene::Transform") != nullptr);
    CHECK(reflect::FindType(TestRegistry(), "float") == reflect::FindType(TestRegistry(), "f32"));
    CHECK(
        reflect::TypeOf<rt::scene::Node>(TestRegistry()) == reflect::FindType(TestRegistry(), "rt::scene::Node")
    );
    CHECK(reflect::TypeOf<rt::Channel>(TestRegistry()) != nullptr);
}

TEST_CASE("TypeNamesMatchTheCompiler")
{
    CHECK(reflect::TypeNameOf<rt::scene::Transform>() == "rt::scene::Transform");
    CHECK(reflect::TypeNameOf<rt::Channel>() == "rt::Channel");
    CHECK(reflect::TypeNameOf<f32>() == "f32");
    CHECK(reflect::TypeNameOf<int>() == "i32");
}

TEST_CASE("FieldsInDeclarationOrder")
{
    REQUIRE(Finalized());
    const reflect::TypeInfo* t = reflect::TypeOf<rt::scene::Transform>(TestRegistry());
    REQUIRE(t != nullptr);
    // m_UserData is skipped; m_CacheKey is reflected but transient.
    const char* const names[] = { "m_Scale", "m_Position", "m_Bounds", "m_Channel", "m_Offset", "m_CacheKey" };
    REQUIRE(t->m_FieldCount == 6);
    u32 i = 0;
    for (const reflect::FieldInfo& f : reflect::Fields(*t))
    {
        CHECK(std::strcmp(f.m_Name, names[i]) == 0);
        CHECK(f.m_Type != nullptr);
        ++i;
    }
    const reflect::FieldInfo* scale = reflect::FindField(*t, "m_Scale");
    REQUIRE(scale != nullptr);
    CHECK(scale->m_Offset == offsetof(rt::scene::Transform, m_Scale));
    CHECK(scale->m_Type->m_Kind == reflect::TypeKind::F32);
    const reflect::Attribute* min = reflect::FindAttribute(scale->m_Attributes, scale->m_AttributeCount, "min");
    REQUIRE(min != nullptr);
    CHECK(std::strcmp(min->m_Value, "0.01f") == 0);
    CHECK(reflect::FindAttribute(scale->m_Attributes, scale->m_AttributeCount, "ui.drag") != nullptr);
    const reflect::Attribute* category = reflect::FindAttribute(t->m_Attributes, t->m_AttributeCount, "category");
    REQUIRE(category != nullptr);
    CHECK(std::strcmp(category->m_Value, "Scene") == 0);

    const reflect::FieldInfo* bounds = reflect::FindField(*t, "m_Bounds");
    REQUIRE(bounds != nullptr);
    CHECK((bounds->m_Container == reflect::Container::ARRAY && bounds->m_Count == 2));
    CHECK(bounds->m_Type == reflect::TypeOf<rt::Vec3>(TestRegistry()));
    CHECK((reflect::FindField(*t, "m_CacheKey")->m_Flags & reflect::FieldFlags::TRANSIENT) != 0);
    CHECK(reflect::FindField(*t, "m_UserData") == nullptr);
    CHECK(reflect::FindField(*t, "m_Nope") == nullptr);
}

TEST_CASE("EnumsAndRecords")
{
    REQUIRE(Finalized());
    const reflect::TypeInfo* offset = reflect::TypeOf<rt::Offset>(TestRegistry());
    REQUIRE((offset != nullptr && offset->m_ValueCount == 3));
    CHECK((offset->m_EnumSigned && offset->m_Size == 2));
    CHECK(reflect::FindEnumValue(*offset, "BACK")->m_Value == -3);
    rt::Offset value = rt::Offset::FORWARD;
    CHECK(reflect::ReadEnum(&value, *offset) == 300);
    reflect::WriteEnum(&value, *offset, -3);
    CHECK(value == rt::Offset::BACK);

    const std::vector<const reflect::Record*> nodes = reflect::FindRecords(TestRegistry(), "node");
    REQUIRE(nodes.size() == 2);
    const reflect::MetaValue* inputs = reflect::FindEntry(*nodes[0], "inputs");
    REQUIRE((inputs != nullptr && inputs->m_Kind == reflect::ValueKind::LIST && inputs->m_ItemCount == 3));
    CHECK((std::strcmp(inputs->m_Items[0].m_Key, "factor") == 0 && std::strcmp(inputs->m_Items[0].m_Default, "0.5") == 0));
    CHECK(std::strcmp(reflect::FindEntry(*nodes[0], "hlsl")->m_Text, "lerp(a, b, factor)") == 0);
}

TEST_CASE("JsonRoundTripNested")
{
    REQUIRE(Finalized());
    const reflect::TypeInfo* sceneType = reflect::TypeOf<rt::scene::Scene>(TestRegistry());
    REQUIRE(sceneType != nullptr);
    rt::scene::Scene scene;
    scene.m_Version = 42;
    for (int i = 0; i < 3; ++i)
    {
        scene.m_Nodes.push_back(MakeNode(i));
    }
    for (bool fast : { true, false })
    {
        for (bool pretty : { false, true })
        {
            reflect::JsonOptions options;
            options.m_UseFastPaths = fast;
            options.m_Pretty = pretty;
            std::string text;
            reflect::WriteJson(text, &scene, *sceneType, options);
            CHECK(text.find("m_CacheKey") == std::string::npos); // transient
            CHECK(text.find("\"BLUE\"") != std::string::npos);
            rt::scene::Scene back;
            const reflect::JsonResult r = reflect::ReadJson(text, &back, *sceneType, options);
            CHECK_MESSAGE(r.m_Ok, r.m_Message.c_str());
            REQUIRE(back.m_Nodes.size() == 3);
            CHECK(back.m_Version == 42);
            for (int i = 0; i < 3; ++i)
            {
                CHECK(SameNode(back.m_Nodes[static_cast<size_t>(i)], scene.m_Nodes[static_cast<size_t>(i)]));
            }
            CHECK(back.m_Nodes[0].m_Transform.m_CacheKey == 0); // not written, not read
            // Writing again gives the same bytes.
            std::string again;
            reflect::WriteJson(again, &back, *sceneType, options);
            CHECK(again == text);
        }
    }
}

TEST_CASE("JsonFastAndGenericAgree")
{
    REQUIRE(Finalized());
    const reflect::TypeInfo* nodeType = reflect::TypeOf<rt::scene::Node>(TestRegistry());
    const rt::scene::Node node = MakeNode(7);
    std::string fast;
    std::string generic;
    reflect::WriteJson(fast, &node, *nodeType, { false, true });
    reflect::WriteJson(generic, &node, *nodeType, { false, false });
    CHECK(fast == generic);
}

TEST_CASE("JsonReadIsLenient")
{
    REQUIRE(Finalized());
    const reflect::TypeInfo* t = reflect::TypeOf<rt::scene::Transform>(TestRegistry());
    rt::scene::Transform tr;
    tr.m_Scale = 5.0f;
    const char* text =
        R"( { "m_Unknown": { "a": [1, 2, {"b": null}] }, "m_Channel": 1, "m_Bounds": [ {"m_X": 1}, {}, {"m_Y": 9} ],
                            "m_Offset": "FORWARD", "m_CacheKey": 77 } )";
    const reflect::JsonResult r = reflect::ReadJson(text, &tr, *t);
    CHECK_MESSAGE(r.m_Ok, r.m_Message.c_str());
    CHECK(tr.m_Scale == 5.0f);                     // missing: kept
    CHECK(tr.m_Channel == rt::Channel::GREEN);     // number accepted for enums
    CHECK(tr.m_Offset == rt::Offset::FORWARD);
    CHECK(tr.m_Bounds[0].m_X == 1.0f);             // third element of a 2-array ignored
    CHECK(tr.m_CacheKey == 0);                     // transient: skipped
}

TEST_CASE("JsonErrors")
{
    REQUIRE(Finalized());
    const reflect::TypeInfo* node = reflect::TypeOf<rt::scene::Node>(TestRegistry());
    const char* const bad[] = {
        "",
        "{",
        "{\"m_Name\": }",
        "{\"m_Name\": \"unterminated}",
        "{\"m_Tiny\": 128}",
        "{\"m_Short\": -1}",
        "{\"m_Ids\": [1, 2,]}",
        "{\"m_Visible\": maybe}",
        "{\"m_Transform\": {\"m_Channel\": \"PURPLE\"}}",
        "{\"m_Name\": \"x\"} trailing",
        "[1, 2]",
        "{\"m_Name\" \"x\"}",
        "{\"m_Name\": \"\\q\"}",
    };
    for (const char* text : bad)
    {
        for (bool fast : { true, false })
        {
            rt::scene::Node n;
            const reflect::JsonResult r = reflect::ReadJson(text, &n, *node, { false, fast });
            CHECK_MESSAGE(!r.m_Ok, text);
        }
    }
    // Deep nesting in unknown values is bounded, not a stack overflow.
    std::string deep = "{\"m_Unknown\": " + std::string(10000, '[') + std::string(10000, ']') + "}";
    rt::scene::Node n;
    CHECK(!reflect::ReadJson(deep, &n, *node).m_Ok);
}

TEST_CASE("HotReloadReplacesTypes")
{
    reflect::Registry r = reflect::MakeRegistry();
    REFLECT_MODULE_FUNCTION(REFLECT_TEST_MODULE)(r);
    const size_t count = r.m_Types.size();
    REFLECT_MODULE_FUNCTION(REFLECT_TEST_MODULE)(r); // a reloaded module registers again
    CHECK(r.m_Types.size() == count);
    CHECK(reflect::FindRecords(r, "node").size() == 2);
    CHECK(reflect::Finalize(r, nullptr));
}

TEST_CASE("SameFileNameInTwoFolders")
{
    REQUIRE(Finalized());
    const reflect::TypeInfo* tag = reflect::TypeOf<rt::extra::Tag>(TestRegistry());
    REQUIRE(tag != nullptr);
    CHECK((tag->m_FieldCount == 1 && reflect::FindField(*tag, "m_Id") != nullptr));
}
