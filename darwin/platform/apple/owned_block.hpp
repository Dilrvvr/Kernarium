// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <utility>

#if !__has_feature(objc_arc)
#error "ownedBlock returns its block to the caller under automatic reference counting"
#endif

namespace uml::platform::apple {

// A block that owns `call`, for a handler the platform runs after the code that made it has returned (a completion
// handler, on the device's own queue). A block that names a variable which an enclosing C++ lambda captured by
// reference (`[&]`) does not copy that variable: it keeps the reference, and the handler then reads a stack slot that is
// gone. `call` is this function's own parameter, so the block copies it; the lambda that is passed names what it needs
// in its capture list (`[settle, ticket]`), which copies it, through any number of enclosing lambdas.
template <typename Argument, typename Call>
[[nodiscard]] auto ownedBlock(Call call) -> void (^)(Argument)
{
    return ^(Argument argument) {
        call(argument);
    };
}

} // namespace uml::platform::apple
