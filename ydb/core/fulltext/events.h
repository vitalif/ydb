#pragma once

#include <util/generic/hash.h>
#include <util/generic/hash_set.h>
#include <util/generic/string.h>
#include <util/generic/vector.h>

#include <memory>

#include <ydb/core/base/events.h>
#include <ydb/core/scheme/scheme_tabledefs.h>
#include <ydb/public/api/protos/ydb_table.pb.h>

#include <ydb/library/actors/core/event_local.h>

namespace NKikimr::NFulltext {

using TStopwordsPtr = std::shared_ptr<const THashSet<TString>>;
using TCollapseSynonymsPtr = std::shared_ptr<const THashMap<TString, TString>>;
using TExpandSynonymsPtr = std::shared_ptr<const THashMap<TString, TVector<TString>>>;

struct TEvFulltextDict {
    enum EEv {
        EvGet = EventSpaceBegin(TKikimrEvents::ES_FULLTEXT_DICT),
        EvGetResult,

        EvEnd
    };

    static_assert(EvEnd < EventSpaceEnd(TKikimrEvents::ES_FULLTEXT_DICT),
        "expected EvEnd < EventSpaceEnd");

    struct TRequest {
        TString Database;
        TTableId StopwordsTableId;
        TTableId SynonymsTableId;
        Ydb::Table::FulltextIndexSettings::SynonymsMode SynonymsMode;
    };

    // Ask the node's dictionary cache for fulltext index stopwords and/or synonyms.
    // Answer is TEvGetResult, contains the same cookie as the request.
    struct TEvGet : public TEventLocal<TEvGet, EvGet> {
        TRequest Request;

        TEvGet(TRequest request): Request(std::move(request))
        {}
    };

    struct TEvGetResult : public TEventLocal<TEvGetResult, EvGetResult> {
        TRequest Request;
        TString Error;
        TStopwordsPtr Stopwords;
        TCollapseSynonymsPtr CollapseSynonyms;
        TExpandSynonymsPtr ExpandSynonyms;

        TEvGetResult(TRequest request, TStopwordsPtr stopwords, TCollapseSynonymsPtr collapseSynonyms, TExpandSynonymsPtr expandSynonyms)
            : Request(std::move(request))
            , Stopwords(stopwords)
            , CollapseSynonyms(collapseSynonyms)
            , ExpandSynonyms(expandSynonyms)
        {}

        TEvGetResult(TRequest request, TString error)
            : Request(std::move(request))
            , Error(std::move(error))
        {}

        bool IsError() const {
            return !Error.empty();
        }
    };
};

} // namespace NKikimr::NFulltext
