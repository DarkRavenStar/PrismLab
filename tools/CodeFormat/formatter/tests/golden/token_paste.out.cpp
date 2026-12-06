#define CONCAT(left, right) left ## right
#define CONCAT_SPACED(left, right) left ## right
#define CONCAT_LOPSIDED(left, right) left ## right
#define CONCAT_TABS(left, right) left ## right
#define STR(value) #value
#define LOG(format, ...) Print(format, ## __VA_ARGS__)
#define LONG_PASTE(a, b) \
    first_ ## a \
    ## b
#define TEXT "a##b"  // left##right stays in the comment
#define CHARACTER '#'
#define BLOCK(a) a /* x##y */ ## 1
#include "paste##name.h"
int value = a##b;
const char* text = "left##right";
// left##right in a comment
