#pragma once

#include <cinttypes>
#include <string>

#include "cista/reflection/comparable.h"
#include "cista/strong.h"

#include "nigiri/types.h"

namespace nigiri {
struct rt_timetable;
}

namespace motis {

template <typename K, typename V>
using vector_map = nigiri::vector_map<K, V>;

template <typename T>
using hash_set = nigiri::hash_set<T>;

template <typename K,
          typename V,
          typename Hash = cista::hash_all,
          typename Equality = cista::equals_all>
using hash_map = nigiri::hash_map<K, V, Hash, Equality>;

template <typename T>
using basic_string = std::basic_string<T, cista::char_traits<T>>;

}  // namespace motis
