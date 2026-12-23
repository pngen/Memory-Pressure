#include "test_harness.h"

int main(int argc, char** argv) { return mp_test::run_all({argv + 1, argv + argc}); }
