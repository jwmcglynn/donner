/// @file
/// The one definition of metal-cpp's classes, selectors and constants.
///
/// Nothing else belongs in this file. When a program that links Donner statically makes all three
/// definitions below itself, from the same metal-cpp release, they satisfy every reference and the
/// linker leaves this object out instead of reporting duplicates.

#define NS_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#define CA_PRIVATE_IMPLEMENTATION

#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#include <QuartzCore/QuartzCore.hpp>
