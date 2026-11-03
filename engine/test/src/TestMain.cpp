// engine/test/src/TestMain.cpp
// main() for test executables: returns the number of failed tests.
#include <test/TestFramework.h>

int main(int argc, char** argv)
{
    return test::RunAllTests(argc, argv);
}
