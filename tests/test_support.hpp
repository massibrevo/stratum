#pragma once

#include <string_view>

#include <gtest/gtest.h>

#include "stratum/error.hpp"

namespace stratum::test {

template <typename Function>
void expect_error(Function operation, ErrorCode code, std::string_view message = {}) {
    try {
        operation();
        FAIL() << "expected stratum::Error";
    } catch (const Error& error) {
        EXPECT_EQ(error.code(), code);
        EXPECT_NE(std::string_view(error.what()).find(message), std::string_view::npos)
            << error.what();
    }
}

} // namespace stratum::test
