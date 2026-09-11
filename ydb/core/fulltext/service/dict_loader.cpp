#include "dict_loader.h"

#include <ydb/core/fulltext/events.h>

#include <ydb/core/base/tablet_pipecache.h>
#include <ydb/core/tx/datashard/datashard.h>
#include <ydb/core/tx/scheme_cache/scheme_cache.h>

#include <ydb/library/actors/core/actor_bootstrapped.h>
#include <ydb/library/actors/core/hfunc.h>
#include <ydb/library/actors/core/log.h>

#include <util/generic/algorithm.h>
#include <util/string/builder.h>

#define YDB_LOG_THIS_FILE_COMPONENT FULLTEXT_DICT_CACHE

namespace NKikimr::NFulltext {

using namespace NActors;

namespace {

constexpr ui32 ReadMaxRows = 10000;
constexpr ui32 ReadMaxBytes = 4 * 1024 * 1024;

bool IsTextType(NScheme::TTypeId typeId) {
    return typeId == NScheme::NTypeIds::String || typeId == NScheme::NTypeIds::Utf8;
}

class TFulltextDictLoader: public TActorBootstrapped<TFulltextDictLoader> {
    enum class EPhase {
        Stopwords,
        Synonyms,
        Done,
    };

public:
    static constexpr NKikimrServices::TActivity::EType ActorActivityType() {
        return NKikimrServices::TActivity::FULLTEXT_DICT_LOADER;
    }

    TFulltextDictLoader(const TActorId& owner, ui64 cookie, TEvFulltextDict::TRequest request, ui64 maxDictBytes)
        : Owner(owner)
        , Cookie(cookie)
        , Request(std::move(request))
        , MaxDictBytes(maxDictBytes)
    {}

    void Bootstrap() {
        Become(&TThis::StateWork);
        StartNextPhase(EPhase::Stopwords);
    }

private:
    STFUNC(StateWork) {
        switch (ev->GetTypeRewrite()) {
            hFunc(TEvTxProxySchemeCache::TEvNavigateKeySetResult, Handle);
            hFunc(TEvTxProxySchemeCache::TEvResolveKeySetResult, Handle);
            hFunc(TEvDataShard::TEvReadResult, Handle);
            hFunc(TEvPipeCache::TEvDeliveryProblem, Handle);
            cFunc(TEvents::TEvPoison::EventType, PassAway);
            default:
                YDB_LOG_WARN("Unexpected event",
                    {"type", ev->GetTypeRewrite()});
        }
    }

    // -- phase driving ------------------------------------------------------------------

    void StartNextPhase(EPhase phase) {
        Phase = phase;
        switch (Phase) {
            case EPhase::Stopwords:
                if (Request.StopwordsTableId) {
                    Stopwords = std::make_shared<THashSet<TString>>();
                    Navigate(Request.StopwordsTableId);
                    return;
                }
                StartNextPhase(EPhase::Synonyms);
                return;
            case EPhase::Synonyms:
                if (Request.SynonymsTableId) {
                    if (Request.SynonymsMode == Ydb::Table::FulltextIndexSettings::EXPAND) {
                        ExpandSynonyms = std::make_shared<THashMap<TString, TVector<TString>>>();
                    } else {
                        CollapseSynonyms = std::make_shared<THashMap<TString, TString>>();
                    }
                    Navigate(Request.SynonymsTableId);
                    return;
                }
                StartNextPhase(EPhase::Done);
                return;
            case EPhase::Done:
                Finish();
                return;
        }
    }

    const TTableId& CurrentTableId() const {
        return Phase == EPhase::Stopwords ? Request.StopwordsTableId : Request.SynonymsTableId;
    }

    TStringBuf CurrentTableKind() const {
        return Phase == EPhase::Stopwords ? TStringBuf("stopwords") : TStringBuf("synonyms");
    }

    // -- scheme resolution --------------------------------------------------------------

    void Navigate(const TTableId& tableId) {
        auto request = MakeHolder<NSchemeCache::TSchemeCacheNavigate>();
        request->DatabaseName = Request.Database;

        NSchemeCache::TSchemeCacheNavigate::TEntry entry;
        entry.TableId = tableId;
        entry.RequestType = NSchemeCache::TSchemeCacheNavigate::TEntry::ERequestType::ByTableId;
        entry.Operation = NSchemeCache::TSchemeCacheNavigate::OpTable;
        entry.SyncVersion = false;
        // Dictionary tables are index impl tables, which live under the index path and are
        // invisible to an ordinary describe.
        entry.ShowPrivatePath = true;
        request->ResultSet.emplace_back(std::move(entry));

        Send(MakeSchemeCacheID(), new TEvTxProxySchemeCache::TEvNavigateKeySet(request.Release()));
    }

    void Handle(TEvTxProxySchemeCache::TEvNavigateKeySetResult::TPtr& ev) {
        auto& resultSet = ev->Get()->Request->ResultSet;
        if (ev->Get()->Request->ErrorCount > 0 || resultSet.size() != 1) {
            Fail(TStringBuilder() << "failed to resolve " << CurrentTableKind()
                << " table " << CurrentTableId());
            return;
        }

        const auto& entry = resultSet[0];
        if (entry.Status != NSchemeCache::TSchemeCacheNavigate::EStatus::Ok) {
            Fail(TStringBuilder() << "failed to resolve " << CurrentTableKind()
                << " table " << CurrentTableId() << ": " << entry.Status);
            return;
        }
        if (entry.TableId.SchemaVersion != CurrentTableId().SchemaVersion) {
            Fail(TStringBuilder() << CurrentTableKind() << " table " << CurrentTableId()
                << " schema version changed to " << entry.TableId.SchemaVersion);
            return;
        }

        TString error;
        if (!BuildColumns(entry, error)) {
            Fail(error);
            return;
        }

        ResolveShards();
    }

    // Pick the columns to read and check the table has the shape the mode requires.
    //
    //   stopwords          key = (word)
    //   synonyms COLLAPSE  key = (word), plus a canonical-form column
    //   synonyms EXPAND    key = (word, synonym)
    //
    // Schemeshard validates the same shape when the index is created; this is the check
    // that keeps a malformed table from being read as though it were well formed.
    bool BuildColumns(const NSchemeCache::TSchemeCacheNavigate::TEntry& entry, TString& error) {
        TVector<const TSysTables::TTableColumnInfo*> keyColumns;
        TVector<const TSysTables::TTableColumnInfo*> valueColumns;
        for (const auto& [_, column] : entry.Columns) {
            if (column.KeyOrder >= 0) {
                keyColumns.push_back(&column);
            } else {
                valueColumns.push_back(&column);
            }
        }
        SortBy(keyColumns, [](const auto* c) { return c->KeyOrder; });
        SortBy(valueColumns, [](const auto* c) { return c->Id; });

        const size_t wantKeyColumns = ExpectsTwoKeyColumns() ? 2 : 1;
        if (keyColumns.size() != wantKeyColumns) {
            error = TStringBuilder() << CurrentTableKind() << " table " << CurrentTableId()
                << " should have " << wantKeyColumns << " key column(s), got " << keyColumns.size();
            return false;
        }

        ReadColumnIds.clear();
        KeyColumnTypes.clear();
        for (const auto* column : keyColumns) {
            KeyColumnTypes.push_back(column->PType);
        }

        // For COLLAPSE the canonical form is a value column; everything else reads key
        // columns only.
        TVector<const TSysTables::TTableColumnInfo*> readColumns(keyColumns);
        if (NeedsCanonicalColumn()) {
            if (valueColumns.empty()) {
                error = TStringBuilder() << "synonyms table " << CurrentTableId()
                    << " in COLLAPSE mode should have a canonical form column";
                return false;
            }
            readColumns.push_back(valueColumns.front());
        }

        for (const auto* column : readColumns) {
            if (!IsTextType(column->PType.GetTypeId())) {
                error = TStringBuilder() << CurrentTableKind() << " table " << CurrentTableId()
                    << " column '" << column->Name << "' should be String or Utf8";
                return false;
            }
            ReadColumnIds.push_back(column->Id);
        }

        return true;
    }

    bool ExpectsTwoKeyColumns() const {
        return Phase == EPhase::Synonyms
            && Request.SynonymsMode == Ydb::Table::FulltextIndexSettings::EXPAND;
    }

    bool NeedsCanonicalColumn() const {
        return Phase == EPhase::Synonyms
            && Request.SynonymsMode == Ydb::Table::FulltextIndexSettings::COLLAPSE;
    }

    void ResolveShards() {
        const TVector<TCell> minusInf(KeyColumnTypes.size());
        const TTableRange range(minusInf, true, {}, true, false);

        auto keyDesc = MakeHolder<TKeyDesc>(
            CurrentTableId(), range, TKeyDesc::ERowOperation::Read,
            KeyColumnTypes, TVector<TKeyDesc::TColumnOp>{});

        auto request = MakeHolder<NSchemeCache::TSchemeCacheRequest>();
        request->DatabaseName = Request.Database;
        request->ResultSet.emplace_back(std::move(keyDesc));

        Send(MakeSchemeCacheID(), new TEvTxProxySchemeCache::TEvResolveKeySet(request.Release()));
    }

    void Handle(TEvTxProxySchemeCache::TEvResolveKeySetResult::TPtr& ev) {
        auto* request = ev->Get()->Request.Get();
        if (request->ErrorCount > 0 || request->ResultSet.size() != 1) {
            Fail(TStringBuilder() << "failed to resolve shards of " << CurrentTableKind()
                << " table " << CurrentTableId());
            return;
        }

        const auto& partitions = request->ResultSet[0].KeyDescription->GetPartitions();
        if (partitions.empty()) {
            Fail(TStringBuilder() << CurrentTableKind() << " table " << CurrentTableId()
                << " has no partitions");
            return;
        }

        SendReads(partitions);
    }

    // -- reading ------------------------------------------------------------------------

    void SendReads(const TVector<TKeyDesc::TPartitionInfo>& partitions) {
        AFL_ENSURE(ActiveReads.empty());

        // Each shard is asked for the whole key range and answers with the rows it owns, so
        // the partition boundaries are needed only to enumerate the shards.
        const TVector<TCell> minusInf(KeyColumnTypes.size());
        const TSerializedTableRange fullRange(minusInf, true, {}, true);

        for (const auto& partition : partitions) {
            const ui64 readId = NextReadId++;

            auto request = std::make_unique<TEvDataShard::TEvRead>();
            auto& record = request->Record;
            record.SetReadId(readId);
            record.MutableTableId()->SetOwnerId(CurrentTableId().PathId.OwnerId);
            record.MutableTableId()->SetTableId(CurrentTableId().PathId.LocalPathId);
            record.MutableTableId()->SetSchemaVersion(CurrentTableId().SchemaVersion);
            for (ui32 columnId : ReadColumnIds) {
                record.AddColumns(columnId);
            }
            record.SetResultFormat(NKikimrDataEvents::FORMAT_CELLVEC);
            record.SetMaxRows(ReadMaxRows);
            record.SetMaxBytes(ReadMaxBytes);
            request->Ranges.emplace_back(fullRange);

            ActiveReads[readId] = TReadState{partition.ShardId, 0};

            Send(MakePipePerNodeCacheID(false),
                new TEvPipeCache::TEvForward(request.release(), partition.ShardId,
                    TEvPipeCache::TEvForwardOptions{.AutoConnect = true, .Subscribe = true}),
                IEventHandle::FlagTrackDelivery, readId);
        }
    }

    void Handle(TEvDataShard::TEvReadResult::TPtr& ev) {
        auto* msg = ev->Get();
        const auto& record = msg->Record;
        const ui64 readId = record.GetReadId();

        auto readIt = ActiveReads.find(readId);
        if (readIt == ActiveReads.end()) {
            return; // stale result from an already finished or abandoned read
        }

        if (record.GetStatus().GetCode() != Ydb::StatusIds::SUCCESS) {
            Fail(TStringBuilder() << "failed to read " << CurrentTableKind() << " table "
                << CurrentTableId() << " from shard " << readIt->second.ShardId << ": "
                << Ydb::StatusIds::StatusCode_Name(record.GetStatus().GetCode()));
            return;
        }

        for (size_t row = 0; row < msg->GetRowsCount(); ++row) {
            if (!ConsumeRow(msg->GetCells(row))) {
                return; // Fail already reported
            }
        }

        if (record.GetFinished()) {
            ActiveReads.erase(readIt);
            if (ActiveReads.empty()) {
                StartNextPhase(Phase == EPhase::Stopwords ? EPhase::Synonyms : EPhase::Done);
            }
            return;
        }

        readIt->second.LastSeqNo = record.GetSeqNo();

        auto ack = std::make_unique<TEvDataShard::TEvReadAck>();
        ack->Record.SetReadId(readId);
        ack->Record.SetSeqNo(readIt->second.LastSeqNo);
        ack->Record.SetMaxRows(ReadMaxRows);
        ack->Record.SetMaxBytes(ReadMaxBytes);
        Send(MakePipePerNodeCacheID(false),
            new TEvPipeCache::TEvForward(ack.release(), readIt->second.ShardId),
            IEventHandle::FlagTrackDelivery, readId);
    }

    void Handle(TEvPipeCache::TEvDeliveryProblem::TPtr& ev) {
        Fail(TStringBuilder() << "failed to reach shard " << ev->Get()->TabletId
            << " while reading " << CurrentTableKind() << " table " << CurrentTableId());
    }

    // Returns false once the dictionary has outgrown its ceiling, having reported the
    // failure. Rows with a null in any read column are skipped rather than failing the whole
    // load: a null cannot be a token, so it can only ever be dead weight in the table.
    bool ConsumeRow(TConstArrayRef<TCell> cells) {
        if (cells.size() < ReadColumnIds.size()) {
            Fail(TStringBuilder() << "short row in " << CurrentTableKind() << " table "
                << CurrentTableId());
            return false;
        }

        ui64 rowSize = 0;
        for (size_t i = 0; i < ReadColumnIds.size(); ++i) {
            if (cells[i].IsNull()) {
                return true;
            }
            rowSize += cells[i].Size();
        }

        if (Phase == EPhase::Stopwords) {
            Stopwords->insert(TString(cells[0].AsBuf()));
            StopwordsByteSize += rowSize;
            if (StopwordsByteSize > MaxDictBytes) {
                Fail(TStringBuilder() << MaxDictBytes << " stopwords table size exceeded");
                return false;
            }
        } else {
            if (Request.SynonymsMode == Ydb::Table::FulltextIndexSettings::COLLAPSE) {
                (*CollapseSynonyms)[TString(cells[0].AsBuf())] = TString(cells[1].AsBuf());
            } else {
                (*ExpandSynonyms)[TString(cells[0].AsBuf())].emplace_back(cells[1].AsBuf());
            }
            SynonymsByteSize += rowSize;
            if (SynonymsByteSize > MaxDictBytes) {
                Fail(TStringBuilder() << MaxDictBytes << " synonyms table size exceeded");
                return false;
            }
        }

        return true;
    }

    // -- completion ---------------------------------------------------------------------

    void Finish() {
        YDB_LOG_DEBUG("Fulltext dictionaries read",
            {"stopwordsTableId", Request.StopwordsTableId},
            {"synonymsTableId", Request.SynonymsTableId},
            {"synonymsMode", Ydb::Table::FulltextIndexSettings::SynonymsMode_Name(Request.SynonymsMode)},
            {"stopwordsSize", StopwordsByteSize},
            {"synonymsSize", SynonymsByteSize});
        Send(Owner, new TEvFulltextDict::TEvGetResult(Request, Stopwords, CollapseSynonyms, ExpandSynonyms), 0, Cookie);
        PassAway();
    }

    void Fail(const TString& error) {
        Send(Owner, new TEvFulltextDict::TEvGetResult(Request, error), 0, Cookie);
        PassAway();
    }

    void PassAway() override {
        Send(MakePipePerNodeCacheID(false), new TEvPipeCache::TEvUnlink(0));
        TActorBootstrapped::PassAway();
    }

private:
    struct TReadState {
        ui64 ShardId = 0;
        ui64 LastSeqNo = 0;
    };

    const TActorId Owner;
    const ui64 Cookie;
    const TEvFulltextDict::TRequest Request;
    const ui64 MaxDictBytes;

    EPhase Phase = EPhase::Stopwords;

    TVector<NScheme::TTypeInfo> KeyColumnTypes;
    TVector<ui32> ReadColumnIds;

    ui64 NextReadId = 1;
    THashMap<ui64, TReadState> ActiveReads;

    std::shared_ptr<THashSet<TString>> Stopwords;
    std::shared_ptr<THashMap<TString, TString>> CollapseSynonyms;
    std::shared_ptr<THashMap<TString, TVector<TString>>> ExpandSynonyms;

    ui64 StopwordsByteSize = 0;
    ui64 SynonymsByteSize = 0;
};

} // namespace

IActor* CreateFulltextDictLoader(const TActorId& owner, ui64 cookie, TEvFulltextDict::TRequest request, ui64 maxDictBytes)
{
    return new TFulltextDictLoader(owner, cookie, request, maxDictBytes);
}

} // namespace NKikimr::NFulltext
