#pragma once

#include <ydb/library/actors/core/actor.h>

#include <util/generic/size_literals.h>

namespace NKikimr::NFulltext {

// Node-local fulltext dictionary service
inline NActors::TActorId MakeFulltextDictCacheId() {
    const char name[12] = "ft_dict_cch";
    return NActors::TActorId(0, TStringBuf(name, 12));
}

struct TFulltextDictCacheConfig {
    // Starting budget, used until the memory controller sends the first TEvConsumerLimit.
    ui64 LimitBytes = 100_MB;

    // Hard ceiling on a single dictionary. Larger dictionaries are rejected.
    ui64 MaxDictBytes = 20_MB;

    // Eviction interval. Entries pinned by an in-flight write or query cannot be
    // dropped on demand, so the limit is honoured lazily as they become unreferenced.
    TDuration EvictionInterval = TDuration::Seconds(5);
};

NActors::IActor* CreateFulltextDictCache(const TFulltextDictCacheConfig& config = {});

} // namespace NKikimr::NFulltext
