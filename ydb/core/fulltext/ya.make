LIBRARY()

# Leaf module: the dictionary types, the cache's event protocol, and its service id.
#
# Deliberately free of any dependency on ydb/core/tx/datashard or the scheme cache, so that
# ydb/core/tx/datashard (which compiles build_index/fulltext.cpp) can depend on it without a
# cycle. The actor that implements the service lives in ./cache, which does depend on those.

SRCS(
    events.h
)

PEERDIR(
    ydb/core/base
    ydb/core/scheme
    ydb/library/actors/core
    ydb/public/api/protos
)

END()

RECURSE(
    service
)
