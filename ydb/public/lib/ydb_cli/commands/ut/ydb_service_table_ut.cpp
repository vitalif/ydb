#include <ydb/public/lib/ydb_cli/commands/ydb_service_table.h>

#include <ydb/public/api/protos/ydb_table.pb.h>
#include <library/cpp/testing/unittest/registar.h>

namespace NYdb::NConsoleClient {
namespace {

NTable::TTableDescription MakeTableDescription(
    const std::vector<std::pair<std::string, EPrimitiveType>>& columns,
    const std::vector<std::string>& primaryKey)
{
    NTable::TTableBuilder builder;
    for (const auto& [name, type] : columns) {
        builder.AddNonNullableColumn(name, type);
    }
    builder.SetPrimaryKeyColumns(primaryKey);
    return builder.Build();
}

std::vector<std::string> GetKeyColumnNames(const std::vector<std::pair<std::string, TType>>& keyColumns) {
    std::vector<std::string> result;
    result.reserve(keyColumns.size());
    for (const auto& [name, type] : keyColumns) {
        Y_UNUSED(type);
        result.push_back(name);
    }
    return result;
}

Ydb::Table::ExplicitPartitions SerializePartitions(const NTable::TExplicitPartitions& partitions) {
    Ydb::Table::ExplicitPartitions proto;
    partitions.SerializeTo(proto);
    return proto;
}

} // namespace

Y_UNIT_TEST_SUITE(IndexAddPartitionKeys) {
    Y_UNIT_TEST(BuildKeyColumnsForSecondaryGlobalIndex) {
        auto tableDescription = MakeTableDescription(
            {{"key", EPrimitiveType::Uint64}, {"uniq", EPrimitiveType::Uint64}, {"value", EPrimitiveType::Utf8}},
            {"key"});

        auto keyColumns = NIndexAddHelpers::BuildIndexKeyColumns(
            NTable::EIndexType::GlobalUnique, {"uniq"}, tableDescription);

        UNIT_ASSERT_VALUES_EQUAL(GetKeyColumnNames(keyColumns), (std::vector<std::string>{"uniq", "key"}));
    }

    Y_UNIT_TEST(BuildKeyColumnsDeduplicatesPrimaryKeyColumns) {
        auto tableDescription = MakeTableDescription(
            {{"key", EPrimitiveType::Uint64}, {"value", EPrimitiveType::Utf8}},
            {"key"});

        auto keyColumns = NIndexAddHelpers::BuildIndexKeyColumns(
            NTable::EIndexType::GlobalSync, {"key"}, tableDescription);

        UNIT_ASSERT_VALUES_EQUAL(GetKeyColumnNames(keyColumns), (std::vector<std::string>{"key"}));
    }

    Y_UNIT_TEST(BuildKeyColumnsForFulltextIndexes) {
        auto tableDescription = MakeTableDescription(
            {{"key", EPrimitiveType::Uint64}, {"lang", EPrimitiveType::Utf8}, {"body", EPrimitiveType::Utf8}},
            {"key"});

        for (auto indexType : {NTable::EIndexType::GlobalFulltextPlain, NTable::EIndexType::GlobalFulltextRelevance}) {
            auto tokenOnlyKey = NIndexAddHelpers::BuildIndexKeyColumns(indexType, {"body"}, tableDescription);
            UNIT_ASSERT_VALUES_EQUAL(GetKeyColumnNames(tokenOnlyKey), (std::vector<std::string>{"__ydb_token"}));
            UNIT_ASSERT_VALUES_EQUAL(
                TTypeParser(tokenOnlyKey[0].second).GetPrimitive(),
                EPrimitiveType::Utf8);

            auto prefixedKey = NIndexAddHelpers::BuildIndexKeyColumns(indexType, {"lang", "body"}, tableDescription);
            UNIT_ASSERT_VALUES_EQUAL(GetKeyColumnNames(prefixedKey), (std::vector<std::string>{"lang", "__ydb_token"}));
            UNIT_ASSERT_VALUES_EQUAL(TTypeParser(prefixedKey[0].second).GetPrimitive(), EPrimitiveType::Utf8);
            UNIT_ASSERT_VALUES_EQUAL(TTypeParser(prefixedKey[1].second).GetPrimitive(), EPrimitiveType::Utf8);
        }
    }

    Y_UNIT_TEST(ParseSingleUint64SplitPoint) {
        std::vector<std::pair<std::string, TType>> keyColumns = {
            {"uniq", TTypeBuilder().Primitive(EPrimitiveType::Uint64).Build()},
        };

        auto [partitions, count] = NIndexAddHelpers::ParseExplicitPartitionsFromJson("[1000]", keyColumns);
        UNIT_ASSERT_VALUES_EQUAL(count, 1);

        auto proto = SerializePartitions(partitions);
        UNIT_ASSERT_VALUES_EQUAL(proto.split_points_size(), 1);
        const auto& splitPoint = proto.split_points(0);
        UNIT_ASSERT_VALUES_EQUAL(splitPoint.type().tuple_type().elements_size(), 1);
        UNIT_ASSERT(splitPoint.type().tuple_type().elements(0).optional_type().item().type_id() == Ydb::Type::UINT64);
        UNIT_ASSERT_VALUES_EQUAL(splitPoint.value().items_size(), 1);
        UNIT_ASSERT_VALUES_EQUAL(splitPoint.value().items(0).uint64_value(), 1000);
    }

    Y_UNIT_TEST(ParseMultipleUint64SplitPoints) {
        std::vector<std::pair<std::string, TType>> keyColumns = {
            {"uniq", TTypeBuilder().Primitive(EPrimitiveType::Uint64).Build()},
        };

        auto [partitions, count] = NIndexAddHelpers::ParseExplicitPartitionsFromJson("[[1000],[2000]]", keyColumns);
        UNIT_ASSERT_VALUES_EQUAL(count, 2);

        auto proto = SerializePartitions(partitions);
        UNIT_ASSERT_VALUES_EQUAL(proto.split_points_size(), 2);
        UNIT_ASSERT_VALUES_EQUAL(proto.split_points(0).value().items(0).uint64_value(), 1000);
        UNIT_ASSERT_VALUES_EQUAL(proto.split_points(1).value().items(0).uint64_value(), 2000);
    }

    Y_UNIT_TEST(ParseCompositeSplitPoint) {
        std::vector<std::pair<std::string, TType>> keyColumns = {
            {"uniq", TTypeBuilder().Primitive(EPrimitiveType::Uint64).Build()},
            {"pk", TTypeBuilder().Primitive(EPrimitiveType::Utf8).Build()},
        };

        auto [partitions, count] = NIndexAddHelpers::ParseExplicitPartitionsFromJson("[[1000,\"abc\"]]", keyColumns);
        UNIT_ASSERT_VALUES_EQUAL(count, 1);

        auto proto = SerializePartitions(partitions);
        UNIT_ASSERT_VALUES_EQUAL(proto.split_points_size(), 1);
        const auto& splitPoint = proto.split_points(0);
        UNIT_ASSERT_VALUES_EQUAL(splitPoint.type().tuple_type().elements_size(), 2);
        UNIT_ASSERT(splitPoint.type().tuple_type().elements(0).optional_type().item().type_id() == Ydb::Type::UINT64);
        UNIT_ASSERT(splitPoint.type().tuple_type().elements(1).optional_type().item().type_id() == Ydb::Type::UTF8);
        UNIT_ASSERT_VALUES_EQUAL(splitPoint.value().items_size(), 2);
        UNIT_ASSERT_VALUES_EQUAL(splitPoint.value().items(0).uint64_value(), 1000);
        UNIT_ASSERT_VALUES_EQUAL(splitPoint.value().items(1).text_value(), "abc");
    }

    Y_UNIT_TEST(ParseFulltextTokenSplitPoints) {
        std::vector<std::pair<std::string, TType>> keyColumns = {
            {"__ydb_token", TTypeBuilder().Primitive(EPrimitiveType::Utf8).Build()},
        };

        auto [partitions, count] = NIndexAddHelpers::ParseExplicitPartitionsFromJson("[[\"aaa\"],[\"bbb\"]]", keyColumns);
        UNIT_ASSERT_VALUES_EQUAL(count, 2);

        auto proto = SerializePartitions(partitions);
        UNIT_ASSERT_VALUES_EQUAL(proto.split_points_size(), 2);
        UNIT_ASSERT_VALUES_EQUAL(proto.split_points(0).value().items(0).text_value(), "aaa");
        UNIT_ASSERT_VALUES_EQUAL(proto.split_points(1).value().items(0).text_value(), "bbb");
    }

    Y_UNIT_TEST(ParseRejectsInvalidPartitionKeys) {
        std::vector<std::pair<std::string, TType>> keyColumns = {
            {"uniq", TTypeBuilder().Primitive(EPrimitiveType::Uint64).Build()},
        };

        UNIT_ASSERT_EXCEPTION_CONTAINS(
            NIndexAddHelpers::ParseExplicitPartitionsFromJson("not-json", keyColumns),
            TMisuseException,
            "Can't parse");
        UNIT_ASSERT_EXCEPTION_CONTAINS(
            NIndexAddHelpers::ParseExplicitPartitionsFromJson("[]", keyColumns),
            TMisuseException,
            "non-empty array");
        UNIT_ASSERT_EXCEPTION_CONTAINS(
            NIndexAddHelpers::ParseExplicitPartitionsFromJson("[[1000,2000]]", keyColumns),
            TMisuseException,
            "more elements");
    }

    Y_UNIT_TEST(BuildKeyColumnsRejectsUnsupportedCases) {
        auto tableDescription = MakeTableDescription(
            {{"key", EPrimitiveType::Uint64}, {"body", EPrimitiveType::Utf8}},
            {"key"});

        UNIT_ASSERT_EXCEPTION_CONTAINS(
            NIndexAddHelpers::BuildIndexKeyColumns(NTable::EIndexType::GlobalJson, {"body"}, tableDescription),
            TMisuseException,
            "supported only");
        UNIT_ASSERT_EXCEPTION_CONTAINS(
            NIndexAddHelpers::BuildIndexKeyColumns(NTable::EIndexType::GlobalUnique, {}, tableDescription),
            TMisuseException,
            "--columns is empty");
        UNIT_ASSERT_EXCEPTION_CONTAINS(
            NIndexAddHelpers::BuildIndexKeyColumns(NTable::EIndexType::GlobalUnique, {"missing"}, tableDescription),
            TMisuseException,
            "not found");
    }
}

} // namespace NYdb::NConsoleClient
