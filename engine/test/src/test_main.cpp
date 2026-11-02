// engine/test/src/test_main.cpp
// main() for test executables: returns the number of failed tests.
#include <test/test.h>

int main(int argc, char** argv)
{
    return test::RunAllTests(argc, argv);
}
