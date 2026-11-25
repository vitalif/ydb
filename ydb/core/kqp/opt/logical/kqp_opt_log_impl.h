#pragma once

#include <ydb/core/kqp/opt/kqp_opt_impl.h>
#include <ydb/core/kqp/common/kqp_yql.h>
#include <yql/essentials/core/extract_predicate/extract_predicate.h>
#include <yql/essentials/core/yql_expr_type_annotation.h>

namespace NKikimr::NKqp::NOpt {

NYql::TPredicateExtractorSettings MakeKqpExtractorSettings(const TKqpOptimizeContext& kqpCtx);

struct TKqpMatchReadResult {
    NYql::NNodes::TExprBase Read;
    NYql::NNodes::TMaybeNode<NYql::NNodes::TCoExtractMembers> ExtractMembers;
    NYql::NNodes::TMaybeNode<NYql::NNodes::TCoFilterNullMembers> FilterNullMembers;
    NYql::NNodes::TMaybeNode<NYql::NNodes::TCoSkipNullMembers> SkipNullMembers;
    NYql::NNodes::TMaybeNode<NYql::NNodes::TCoFlatMap> FlatMap;

    NYql::NNodes::TExprBase BuildProcessNodes(NYql::NNodes::TExprBase input, NYql::TExprContext& ctx) const;
};

TMaybe<TKqpMatchReadResult> MatchRead(NYql::NNodes::TExprBase node,
    std::function<bool(NYql::NNodes::TExprBase)> matchFunc);

template<typename TRead>
TMaybe<TKqpMatchReadResult> MatchRead(NYql::NNodes::TExprBase node) {
    return MatchRead(node, [] (NYql::NNodes::TExprBase node) { return node.Maybe<TRead>().IsValid(); });
}

NYql::NNodes::TMaybeNode<NYql::NNodes::TKqlKeyInc> GetRightTableKeyPrefix(const NYql::NNodes::TKqlKeyRange& range);

NYql::NNodes::TCoLambda MakeFilterForRange(NYql::NNodes::TKqlKeyRange range, NYql::TExprContext& ctx, NYql::TPositionHandle pos, TVector<TString> keyColumns);

bool ExtractUsedFields(const NYql::TExprNode::TPtr& start, const NYql::TExprNode& arg, TSet<TString>& usedFields, const NYql::TParentsMap& parentsMap, bool allowDependsOn);

struct TPrefixLookup {
    NYql::NNodes::TCoAtomList LookupColumns;
    NYql::NNodes::TCoAtomList ResultColumns;

    NYql::NNodes::TMaybeNode<NYql::NNodes::TCoLambda> Filter;
    TMaybe<TSet<TString>> FilterUsedColumnsHint;

    size_t PrefixSize;
    NYql::NNodes::TExprBase PrefixExpr;

    TString LookupTableName;

    NYql::NNodes::TKqpTable MainTable;
    TString IndexName;
};

// Try to rewrite arbitrary table read to (ExtractMembers (Filter (Lookup LookupColumns) ResultColumns)
TMaybe<TPrefixLookup> RewriteReadToPrefixLookup(NYql::NNodes::TExprBase read, NYql::TExprContext& ctx, const TKqpOptimizeContext& kqpCtx, TMaybe<size_t> maxKeys);

TMaybe<TString> ChooseIndexForLookupJoin(const NYql::TKikimrTableDescription& mainTableDesc, const THashSet<TString>& rightJoinKeys);

NYql::NNodes::TExprBase RedirectReadToIndex(NYql::NNodes::TExprBase read, const TString& indexName, NYql::TExprContext& ctx);

// A non-null expectedRow constrains the prefix-column members to that row and enables
// struct-parameter members as binding values; the value's parameter is not compared to expectedRow.
// Handles `col = <value>` and `(col1, col2, ...) IN (<collection>)`; the IN must cover every
// prefix column and list them in index key order. The collection may be a literal list/set/dict
// or a parameter/struct-member of one.
void TryExtractPrefixValues(const NYql::TExprNode::TPtr& expr, TConstArrayRef<TString> prefixColumns,
    NYql::TPrefixValues& values, const NYql::TExprNode* expectedRow = nullptr);

// Turns the extracted values into the final binding: the IN binding when present, otherwise a
// single row built from the per-column equalities (in index key order). Returns Nothing when a
// prefix column is neither covered by the IN nor equality-bound. An empty prefix column list
// (non-prefixed index) yields an empty binding.
TMaybe<NYql::TKqpReadTableFullTextIndexSettings::TPrefixBinding> BuildPrefixBinding(
    TConstArrayRef<TString> prefixColumns, const NYql::TPrefixValues& values);

// True when the expression has a collection type (List/Tuple/Dict), ignoring an Optional wrapper.
inline bool IsCollectionExpr(NYql::NNodes::TExprBase value) {
    const NYql::TTypeAnnotationNode* type = value.Ref().GetTypeAnn();
    while (type && type->GetKind() == NYql::ETypeAnnotationKind::Optional) {
        type = type->Cast<NYql::TOptionalExprType>()->GetItemType();
    }
    if (!type) {
        return false;
    }
    const auto kind = type->GetKind();
    return kind == NYql::ETypeAnnotationKind::List
        || kind == NYql::ETypeAnnotationKind::Tuple
        || kind == NYql::ETypeAnnotationKind::Dict;
}

// Emits the single "PrefixBinding" setting: leading prefix columns and their IN values
// (flat scalar rows, or one collection expression).
void AppendPrefixBindingSettings(TVector<NYql::NNodes::TCoNameValueTuple>& settings,
    const NYql::TKqpReadTableFullTextIndexSettings::TPrefixBinding& binding,
    NYql::TExprContext& ctx, NYql::TPositionHandle pos);

} // NKikimr::NKqp::NOpt
