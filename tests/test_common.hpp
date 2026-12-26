#pragma once

#include <cstdlib>
#include <iostream>

#define LOCKLESS_CHECK(cond)                                                  \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::cerr << "Check failed: " << #cond << " (" << __FILE__ << ":" \
                      << __LINE__ << ")\n";                                   \
            std::abort();                                                     \
        }                                                                     \
    } while (false)
