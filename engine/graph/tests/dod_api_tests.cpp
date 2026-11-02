// engine/graph/tests/dod_api_tests.cpp
// Runs the shared graph API tests (api_tests.inl) against the DOD flavour, graph::.
// Paradigm: Template machinery. No logic of its own: it picks the flavour (namespace G = graph) and a test-name
// prefix (Dod), then includes the shared test source. The same source is compiled again in entity_variant_api_tests.cpp, so
// both flavours must pass identical tests (that is what keeps the two implementations honest).
#include <graph/graph.h>

namespace G = graph;
#define GRAPH_API_PREFIX Dod
#include "api_tests.inl"
