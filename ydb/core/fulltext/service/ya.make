LIBRARY()

# The dictionary cache actor and its loader. Pulled in only by whoever registers the
# service (driver_lib/run, testlib); consumers need just the leaf module above.

SRCS(
    dict_cache.cpp
    dict_cache.h
    dict_loader.cpp
    dict_loader.h
)

PEERDIR(
    ydb/core/base
    ydb/core/fulltext
    ydb/core/protos
    ydb/core/scheme
    ydb/core/tx/datashard
    ydb/core/tx/scheme_cache
    ydb/library/actors/core
)

YQL_LAST_ABI_VERSION()

END()
