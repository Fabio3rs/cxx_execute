#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#if __cplusplus >= 202002L
#include <ranges>
#include <span>

#if __has_include(<format>)
#include <format>
#endif
#endif

#if __cplusplus > 202002L && __has_include(<print>)
#include <print>
#endif
