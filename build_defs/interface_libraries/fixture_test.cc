/// @file
/// The dynamically linked test executable the interface stub link analysis test inspects.

#include "build_defs/interface_libraries/fixture_lib.h"

int main() {
  return donner::build_defs_test::InterfaceFixtureValue() == 7 ? 0 : 1;
}
