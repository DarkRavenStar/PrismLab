# Targets of engine/ui:
#   engine::ui_text  host-free text: MSDF glyph atlas (packing, generation with msdfgen, jobs), layout, style, CPU reference of the
#                    text shader. No Dear ImGui, no GPU: builds and tests with every compiler.
#   engine::ui       theme, semantic colours, fonts and the node-canvas widget on Dear ImGui (ImDrawList).
# Dear ImGui is not a dependency of engine::ui_text; for engine::ui the consumer provides a target named `imgui` and sets ENGINE_BUILD_UI=ON.

# msdfgen core (MIT, third_party/msdfgen): generator only, no font or image loading. Third-party code: compiled without our warning flags.
set(ENGINE_MSDFGEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/msdfgen")
set(ENGINE_MSDFGEN_SOURCES
    Contour.cpp DistanceMapping.cpp EdgeHolder.cpp MSDFErrorCorrection.cpp Projection.cpp Scanline.cpp Shape.cpp
    contour-combiners.cpp convergent-curve-ordering.cpp edge-coloring.cpp edge-segments.cpp edge-selectors.cpp
    equation-solver.cpp msdf-error-correction.cpp msdfgen.cpp rasterization.cpp render-sdf.cpp sdf-error-estimation.cpp
    shape-description.cpp)
list(TRANSFORM ENGINE_MSDFGEN_SOURCES PREPEND "${ENGINE_MSDFGEN_DIR}/core/")
add_library(engine_msdfgen STATIC ${ENGINE_MSDFGEN_SOURCES})
target_include_directories(engine_msdfgen SYSTEM PUBLIC "${ENGINE_MSDFGEN_DIR}")
target_compile_definitions(engine_msdfgen PUBLIC MSDFGEN_PUBLIC= MSDFGEN_USE_CPP11)
target_compile_features(engine_msdfgen PUBLIC cxx_std_20)

# FreeType 2.14.3 (FTL, third_party/freetype): glyph outlines, metrics and kerning for the atlas. Only what outline loading needs is built
# (TrueType and CFF drivers with their helper modules, see third_party/freetype/include/freetype/config/ftmodule.h); third-party C,
# compiled without our warning flags. The library gets its memory from the allocator the caller passes (FT_New_Library).
enable_language(C)
set(ENGINE_FREETYPE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/freetype")
add_library(engine_freetype STATIC
    ${ENGINE_FREETYPE_DIR}/src/base/ftbase.c ${ENGINE_FREETYPE_DIR}/src/base/ftbbox.c ${ENGINE_FREETYPE_DIR}/src/base/ftdebug.c
    ${ENGINE_FREETYPE_DIR}/src/base/ftbitmap.c ${ENGINE_FREETYPE_DIR}/src/base/ftglyph.c ${ENGINE_FREETYPE_DIR}/src/base/ftmm.c ${ENGINE_FREETYPE_DIR}/src/base/ftinit.c ${ENGINE_FREETYPE_DIR}/src/base/ftsystem.c
    ${ENGINE_FREETYPE_DIR}/src/truetype/truetype.c ${ENGINE_FREETYPE_DIR}/src/sfnt/sfnt.c ${ENGINE_FREETYPE_DIR}/src/psnames/psnames.c
    ${ENGINE_FREETYPE_DIR}/src/cff/cff.c ${ENGINE_FREETYPE_DIR}/src/psaux/psaux.c ${ENGINE_FREETYPE_DIR}/src/pshinter/pshinter.c)
target_include_directories(engine_freetype SYSTEM PUBLIC "${ENGINE_FREETYPE_DIR}/include")
target_compile_definitions(engine_freetype PRIVATE FT2_BUILD_LIBRARY)
set_target_properties(engine_freetype PROPERTIES POSITION_INDEPENDENT_CODE ON)  # linked into the Android .so

add_library(engine_ui_text STATIC src/GlyphPacking.cpp src/MsdfAtlas.cpp src/FreeTypeFont.cpp src/MsdfText.cpp)
add_library(engine::ui_text ALIAS engine_ui_text)
target_include_directories(engine_ui_text PUBLIC include)
# stb_truetype (public domain / MIT, third_party/stb_truetype): outlines and metrics only.
target_include_directories(engine_ui_text SYSTEM PRIVATE third_party/stb_truetype)
target_compile_features(engine_ui_text PUBLIC cxx_std_20)
target_link_libraries(engine_ui_text PUBLIC engine::core engine::reflect PRIVATE engine::jobs engine_msdfgen engine_freetype)
engine_target_warnings(engine_ui_text)
if(TARGET metagen)
    # FontSettings and TextStyle are reflected (inspector, JSON); a build without host metagen (Android cross build) goes without.
    metagen_target(engine_ui_text HEADERS include/ui/MsdfText.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_definitions(engine_ui_text PUBLIC ENGINE_UI_HAS_REFLECT)
endif()

# Font used by the tests (a path to a TrueType file). The host sets it; empty = the font-dependent tests are skipped with a message.
set(ENGINE_UI_TEST_FONT "" CACHE FILEPATH "TrueType font the MSDF atlas tests load")

if(ENGINE_BUILD_TESTS)
    engine_add_tests(engine_ui_text_tests LIBS engine::ui_text engine::jobs SOURCES tests/GlyphPackingTests.cpp tests/MsdfAtlasTests.cpp)
    target_compile_definitions(engine_ui_text_tests PRIVATE ENGINE_UI_TEST_FONT="${ENGINE_UI_TEST_FONT}")
endif()

if(ENGINE_BUILD_UI)
    add_library(engine_ui STATIC src/Color.cpp src/Theme.cpp src/CanvasMath.cpp src/Canvas.cpp src/CanvasDraw.cpp src/MsdfCanvasText.cpp src/Inspector.cpp src/FieldEditStack.cpp)
    add_library(engine::ui ALIAS engine_ui)
    target_include_directories(engine_ui PUBLIC include)
    target_compile_features(engine_ui PUBLIC cxx_std_20)
    target_link_libraries(engine_ui PUBLIC engine::core engine::profile engine::reflect engine::ui_text imgui)
    engine_target_warnings(engine_ui)
    if(TARGET metagen)
        # CanvasStats is reflected; RegisterUiReflection adds it and the text types (FontSettings, TextStyle) to the application's registry.
        metagen_target(engine_ui HEADERS include/ui/Canvas.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_sources(engine_ui PRIVATE src/UiReflection.cpp)
    endif()

    if(ENGINE_BUILD_TESTS)
        engine_add_tests(engine_ui_tests LIBS engine::ui SOURCES tests/CanvasMathTests.cpp tests/CanvasLogicTests.cpp tests/FieldEditStackTests.cpp)
        if(TARGET metagen)
            target_sources(engine_ui_tests PRIVATE tests/UiReflectionTests.cpp)
        endif()
    endif()
endif()
