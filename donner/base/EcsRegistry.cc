#include "donner/base/EcsRegistry.h"

namespace entt {

template class basic_sparse_set<entity>;
template class basic_storage<entity, entity>;
template class basic_sigh_mixin<basic_storage<entity, entity>, basic_registry<entity>>;
template class basic_registry<entity>;
template class basic_handle<basic_registry<entity>>;

}  // namespace entt
