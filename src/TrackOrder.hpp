#pragma once

#include <algorithm>
#include <cstddef>

namespace mr::order {
template <class Container>
bool move(Container& list,size_t from,size_t to) {
    if (from==to || from>=list.size() || to>=list.size()) return false;
    auto first = list.begin();
    if (from<to) std::rotate(first+from,first+from+1,first+to+1);
    else std::rotate(first+to,first+from,first+from+1);
    return true;
}

inline size_t relocated(size_t index,size_t from,size_t to) {
    if (index==from) return to;
    if (from<index && index<=to) return index-1;
    if (to<=index && index<from) return index+1;
    return index;
}
}
