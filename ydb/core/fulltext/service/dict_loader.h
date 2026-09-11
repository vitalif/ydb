#pragma once

#include <ydb/core/fulltext/events.h>

#include <ydb/library/actors/core/actor.h>

namespace NKikimr::NFulltext {

// Fulltext dictionary loader: resolves tables, reads them via TEvRead and replies to TFulltextDictCache.
NActors::IActor* CreateFulltextDictLoader(const NActors::TActorId& owner, ui64 cookie,
    TEvFulltextDict::TRequest request, ui64 maxDictBytes);

} // namespace NKikimr::NFulltext
