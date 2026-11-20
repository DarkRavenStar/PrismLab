// engine/test/TestMain.cpp
// main() for test executables: returns the number of failed tests.
#include <test/TestFramework.h>

int main(int argc, char** argv)
{
    // 0 or 1, not the count: an exit code is taken modulo 256 on POSIX, so 256 failures would read as success.
    return test::RunAllTests(argc, argv) == 0 ? 0 : 1;
}
