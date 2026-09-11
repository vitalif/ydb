#include "dict_loader.h"

#include <ydb/core/base/memory_controller_iface.h>
#include <ydb/core/fulltext/service/dict_cache.h>
#include <ydb/core/fulltext/events.h>

#include <ydb/library/actors/core/actor_bootstrapped.h>
#include <ydb/library/actors/core/hfunc.h>
#include <ydb/library/actors/core/log.h>

#include <util/generic/algorithm.h>
#include <util/string/builder.h>

#define YDB_LOG_THIS_FILE_COMPONENT FULLTEXT_DICT_CACHE

namespace NKikimr::NFulltext {

struct TDictsKey {
    NKikimr::TTableId StopwordsTableId;
    NKikimr::TTableId SynonymsTableId;
    size_t Hash() const {
        return CombineHashes(StopwordsTableId.Hash(), SynonymsTableId.Hash());
    }
    bool operator==(const TDictsKey& other) const {
        return StopwordsTableId == other.StopwordsTableId && SynonymsTableId == other.SynonymsTableId;
    }
};

}

template <>
struct THash<NKikimr::NFulltext::TDictsKey> {
    size_t operator()(const NKikimr::NFulltext::TDictsKey& key) const noexcept {
        return key.Hash();
    }
};

namespace NKikimr::NFulltext {

using namespace NActors;

namespace {

class TFulltextDictCache: public TActorBootstrapped<TFulltextDictCache> {
    struct TEntry {
        TEvFulltextDict::TRequest Request;
        TStopwordsPtr Stopwords;
        TCollapseSynonymsPtr CollapseSynonyms;
        TExpandSynonymsPtr ExpandSynonyms;
        ui64 ByteSize = 0;
        ui64 LastUsed = 0; // logical clock, for LRU among unpinned entries
    };

    struct TWaiter {
        TActorId Sender;
        ui64 Cookie = 0;
    };

    struct TPendingLoad {
        TActorId Loader;
        TVector<TWaiter> Waiters;
    };

public:
    static constexpr NKikimrServices::TActivity::EType ActorActivityType() {
        return NKikimrServices::TActivity::FULLTEXT_DICT_CACHE;
    }

    explicit TFulltextDictCache(const TFulltextDictCacheConfig& config)
        : Config(config)
        , LimitBytes(config.LimitBytes)
    {}

    void Bootstrap() {
        Send(NMemory::MakeMemoryControllerId(),
            new NMemory::TEvConsumerRegister(NMemory::EMemoryConsumerKind::FulltextDictCache));

        Become(&TThis::StateWork);
        Schedule(Config.EvictionInterval, new TEvents::TEvWakeup());

        YDB_LOG_INFO("Fulltext dictionary cache started",
            {"limitBytes", LimitBytes},
            {"maxDictBytes", Config.MaxDictBytes});
    }

private:
    STFUNC(StateWork) {
        switch (ev->GetTypeRewrite()) {
            hFunc(TEvFulltextDict::TEvGet, Handle);
            hFunc(TEvFulltextDict::TEvGetResult, Handle);
            hFunc(NMemory::TEvConsumerRegistered, Handle);
            hFunc(NMemory::TEvConsumerLimit, Handle);
            hFunc(TEvents::TEvWakeup, Handle);
            cFunc(TEvents::TEvPoison::EventType, HandlePoison);
            default:
                YDB_LOG_WARN("Unexpected event",
                    {"type", ev->GetTypeRewrite()});
        }
    }

    void Handle(TEvFulltextDict::TEvGet::TPtr& ev) {
        const auto& req = ev->Get()->Request;

        if (!req.StopwordsTableId && !req.SynonymsTableId) {
            Send(ev->Sender, new TEvFulltextDict::TEvGetResult(req, nullptr, nullptr, nullptr), 0, ev->Cookie);
            return;
        }

        TDictsKey key{req.StopwordsTableId, req.SynonymsTableId};
        if (auto* entry = Entries.FindPtr(key)) {
            entry->LastUsed = ++Clock;
            Send(ev->Sender, new TEvFulltextDict::TEvGetResult(entry->Request, entry->Stopwords, entry->CollapseSynonyms, entry->ExpandSynonyms), 0, ev->Cookie);
            return;
        }

        auto& pending = Pending[key];
        pending.Waiters.push_back({ev->Sender, ev->Cookie});
        if (!pending.Loader) {
            pending.Loader = Register(CreateFulltextDictLoader(SelfId(), 0/*LoadCookie*/, req, Config.MaxDictBytes));
            YDB_LOG_DEBUG("Loading fulltext dictionaries",
                {"stopwordsTableId", req.StopwordsTableId},
                {"synonymsTableId", req.SynonymsTableId},
                {"synonymsMode", Ydb::Table::FulltextIndexSettings::SynonymsMode_Name(req.SynonymsMode)},
                {"loader", pending.Loader});
        }
    }

    ui64 CalcSize(TEvFulltextDict::TEvGetResult& msg) {
        static const ui64 entryOverhead = 16;
        ui64 size = 0;
        if (msg.Stopwords) {
            for (auto& word: *msg.Stopwords) {
                size += word.size() + entryOverhead;
            }
        }
        if (msg.CollapseSynonyms) {
            for (auto& p: *msg.CollapseSynonyms) {
                size += p.first.size() + p.second.size() + 2 * entryOverhead;
            }
            for (auto& p: *msg.ExpandSynonyms) {
                size += p.first.size() + 2 * entryOverhead;
                for (auto& syn: p.second) {
                    size += syn.size();
                }
            }
        }
        return size;
    }

    void Handle(TEvFulltextDict::TEvGetResult::TPtr& ev) {
        auto* msg = ev->Get();
        const auto& req = msg->Request;

        TDictsKey key{req.StopwordsTableId, req.SynonymsTableId};
        auto pendingIt = Pending.find(key);
        if (pendingIt == Pending.end()) {
            // Stale reply
            return;
        }
        auto pending = std::move(pendingIt->second);
        Pending.erase(pendingIt);

        if (!msg->IsError()) {
            const ui64 byteSize = CalcSize(*msg);
            Entries[key] = TEntry(req, msg->Stopwords, msg->CollapseSynonyms, msg->ExpandSynonyms, byteSize, ++Clock);
            Consumption += byteSize;
            for (const auto& waiter : pending.Waiters) {
                Send(waiter.Sender, new TEvFulltextDict::TEvGetResult(req, msg->Stopwords,
                    msg->CollapseSynonyms, msg->ExpandSynonyms), 0, waiter.Cookie);
            }
        } else {
            YDB_LOG_ERROR("Failed to load fulltext dictionaries",
                {"stopwordsTableId", req.StopwordsTableId},
                {"synonymsTableId", req.SynonymsTableId},
                {"synonymsMode", Ydb::Table::FulltextIndexSettings::SynonymsMode_Name(req.SynonymsMode)},
                {"error", msg->Error});
            for (const auto& waiter : pending.Waiters) {
                Send(waiter.Sender, new TEvFulltextDict::TEvGetResult(req, msg->Error), 0, waiter.Cookie);
            }
        }

        ReportConsumption();
        Evict();
    }

    void Handle(NMemory::TEvConsumerRegistered::TPtr& ev) {
        MemoryConsumer = std::move(ev->Get()->Consumer);
        ReportConsumption();
    }

    void Handle(NMemory::TEvConsumerLimit::TPtr& ev) {
        LimitBytes = ev->Get()->LimitBytes;
        YDB_LOG_DEBUG("Fulltext dictionary cache limit updated",
            {"limitBytes", LimitBytes},
            {"consumption", Consumption});
        Evict();
    }

    void Handle(TEvents::TEvWakeup::TPtr&) {
        Evict();
        Schedule(Config.EvictionInterval, new TEvents::TEvWakeup());
    }

    void HandlePoison() {
        for (auto& [key, pending] : Pending) {
            Send(pending.Loader, new TEvents::TEvPoison());
        }
        Pending.clear();
        PassAway();
    }

    void ReportConsumption() {
        if (MemoryConsumer) {
            MemoryConsumer->SetConsumption(Consumption);
        }
    }

    // Drop least-recently-used entries not referenced by other threads until the cache fits its budget.
    void Evict() {
        if (Consumption <= LimitBytes) {
            return;
        }

        TVector<std::pair<ui64, TDictsKey>> candidates; // (LastUsed, key)
        for (const auto& [key, entry] : Entries) {
            if (entry.Stopwords.use_count() == 1 &&
                entry.CollapseSynonyms.use_count() == 1 &&
                entry.ExpandSynonyms.use_count() == 1) {
                candidates.emplace_back(entry.LastUsed, key);
            }
        }
        Sort(candidates, [&](const std::pair<ui64, TDictsKey>& a, const std::pair<ui64, TDictsKey>& b) {
            return a.first < b.first;
        });

        ui64 evicted = 0;
        for (const auto& [lastUsed, key] : candidates) {
            if (Consumption <= LimitBytes) {
                break;
            }
            auto it = Entries.find(key);
            Y_ENSURE(it != Entries.end());
            Consumption -= it->second.ByteSize;
            evicted += it->second.ByteSize;
            Entries.erase(it);
        }

        if (evicted) {
            YDB_LOG_INFO("Evicted fulltext dictionaries",
                {"evictedBytes", evicted},
                {"consumption", Consumption},
                {"limitBytes", LimitBytes});
            ReportConsumption();
        } else if (Consumption > LimitBytes) {
            YDB_LOG_WARN("Fulltext dictionary cache over its limit, all entries are in use",
                {"consumption", Consumption},
                {"limitBytes", LimitBytes},
                {"entries", Entries.size()});
        }
    }

private:
    const TFulltextDictCacheConfig Config;

    THashMap<TDictsKey, TEntry> Entries;
    THashMap<TDictsKey, TPendingLoad> Pending;

    ui64 Clock = 0;
    ui64 Consumption = 0;
    ui64 LimitBytes = 0;
    TIntrusivePtr<NMemory::IMemoryConsumer> MemoryConsumer;
};

} // namespace

IActor* CreateFulltextDictCache(const TFulltextDictCacheConfig& config) {
    return new TFulltextDictCache(config);
}

} // namespace NKikimr::NFulltext
