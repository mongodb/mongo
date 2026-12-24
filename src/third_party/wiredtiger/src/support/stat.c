/* DO NOT EDIT: automatically built by dist/stat.py. */

#include "wt_internal.h"

static const char *const __stats_dsrc_desc[] = {
  "autocommit: retries for readonly operations",
  "autocommit: retries for update operations",
  "backup: total modified incremental blocks with compressed data",
  "backup: total modified incremental blocks without compressed data",
  "block-disagg: Bytes read from the shared history store in SLS",
  "block-disagg: Bytes written to the shared history store in SLS",
  "block-disagg: Disaggregated block manager get",
  "block-disagg: Disaggregated block manager get cold page",
  "block-disagg: Disaggregated block manager get from the shared history store in SLS",
  "block-disagg: Disaggregated block manager log handle put failure",
  "block-disagg: Disaggregated block manager page discard calls",
  "block-disagg: Disaggregated block manager put",
  "block-disagg: Disaggregated block manager put cold page",
  "block-disagg: Disaggregated block manager put to the shared history store in SLS",
  "block-disagg: Disaggregated block manager read ahead of materialization frontier",
  "block-manager: allocations requiring file extension",
  "block-manager: blocks allocated",
  "block-manager: blocks freed",
  "block-manager: checkpoint size",
  "block-manager: file allocation unit size",
  "block-manager: file bytes available for reuse",
  "block-manager: file magic number",
  "block-manager: file major version number",
  "block-manager: file size in bytes",
  "block-manager: minor version number",
  "btree-size: deleted key bytes",
  "btree-size: deleted key count",
  "btree-size: deleted value bytes",
  "btree-size: deleted value count",
  "btree-size: internal page bytes",
  "btree-size: internal pages",
  "btree-size: key bytes",
  "btree-size: key count",
  "btree-size: leaf page bytes",
  "btree-size: leaf page-size histogram bucket 0",
  "btree-size: leaf page-size histogram bucket 1",
  "btree-size: leaf page-size histogram bucket 2",
  "btree-size: leaf page-size histogram bucket 3",
  "btree-size: leaf page-size histogram bucket 4",
  "btree-size: leaf page-size histogram bucket 5",
  "btree-size: leaf page-size histogram bucket 6",
  "btree-size: leaf page-size histogram bucket 7",
  "btree-size: leaf page-size histogram bucket 8 (>= pre-compression leaf page budget)",
  "btree-size: leaf page-size histogram bucket count",
  "btree-size: leaf page-size histogram ceiling",
  "btree-size: leaf pages",
  "btree-size: overflow page bytes",
  "btree-size: overflow pages",
  "btree-size: pages skipped for having no on-disk image",
  "btree-size: value bytes",
  "btree-size: value count",
  "btree: btree checkpoint generation",
  "btree: btree clean tree checkpoint expiration time",
  "btree: btree compact in-memory pages selected for rewrite",
  "btree: btree compact pages reviewed",
  "btree: btree compact pages rewritten",
  "btree: btree compact pages skipped",
  "btree: btree expected number of compact bytes rewritten",
  "btree: btree expected number of compact pages rewritten",
  "btree: btree number of pages reconciled during checkpoint",
  "btree: btree skipped by compaction as process would not reduce size",
  "btree: column-store internal pages",
  "btree: column-store variable-size RLE encoded values",
  "btree: column-store variable-size deleted values",
  "btree: column-store variable-size leaf pages",
  "btree: fixed-record size",
  "btree: maximum internal page size",
  "btree: maximum leaf page key size",
  "btree: maximum leaf page size",
  "btree: maximum leaf page value size",
  "btree: maximum tree depth",
  "btree: number of key/value pairs",
  "btree: obsolete on-disk key/value bytes",
  "btree: obsolete on-disk key/value bytes on mixed pages",
  "btree: overflow pages",
  "btree: pages analyzed for obsolete on-disk key/value pairs",
  "btree: pages with obsolete on-disk key/value pairs",
  "btree: row-store empty values",
  "btree: row-store internal pages",
  "btree: row-store leaf page recent average entries (EWMA), or UINT64_MAX if never tracked and "
  "awaiting a tree-walk correction",
  "btree: row-store leaf pages",
  "btree: row-store leaf pages (approximate, incremental), or UINT64_MAX if never tracked and "
  "awaiting a tree-walk correction",
  "btree: time spent walking the tree for checkpoint including dirty page reconciliation time "
  "(usecs)",
  "cache: application threads eviction requested with cache fill ratio < 25%",
  "cache: application threads eviction requested with cache fill ratio >= 25% and < 50%",
  "cache: application threads eviction requested with cache fill ratio >= 50% and < 75%",
  "cache: application threads eviction requested with cache fill ratio >= 75%",
  "cache: application threads eviction skip page with updates or dirty page",
  "cache: bytes currently in the cache",
  "cache: bytes dirty in the cache cumulative",
  "cache: bytes read into cache",
  "cache: bytes released by trimming page read buffers",
  "cache: bytes written from cache",
  "cache: checkpoint blocked page eviction",
  "cache: checkpoint of history store file blocked non-history store page eviction",
  "cache: checkpoint scrub skipped because the page will be left dirty",
  "cache: data source pages selected for eviction unable to be evicted",
  "cache: dirty internal page cannot be evicted in disaggregated storage",
  "cache: eviction gave up due to detecting a disk value without a timestamp behind the last "
  "update on the chain",
  "cache: eviction gave up due to detecting a tombstone without a timestamp ahead of the selected "
  "on disk update",
  "cache: eviction gave up due to detecting a tombstone without a timestamp ahead of the selected "
  "on disk update after validating the update chain",
  "cache: eviction gave up due to detecting update chain entries without timestamps after the "
  "selected on disk update",
  "cache: eviction gave up due to needing to remove a record from the history store but checkpoint "
  "is running",
  "cache: eviction gave up due to no progress being made",
  "cache: eviction server skipped the pages when prefetching",
  "cache: eviction walk pages queued that had updates",
  "cache: eviction walk pages queued that were clean",
  "cache: eviction walk pages queued that were dirty",
  "cache: eviction walk pages seen that had updates",
  "cache: eviction walk pages seen that were clean",
  "cache: eviction walk pages seen that were dirty",
  "cache: eviction walk passes of a file",
  "cache: eviction walk target pages histogram - 0-9",
  "cache: eviction walk target pages histogram - 10-31",
  "cache: eviction walk target pages histogram - 128 and higher",
  "cache: eviction walk target pages histogram - 32-63",
  "cache: eviction walk target pages histogram - 64-128",
  "cache: eviction walk target pages reduced due to history store cache pressure",
  "cache: garbage collection from the ingest btree page is skipped because the prune timestamp has "
  "not moved",
  "cache: hazard pointer blocked page eviction",
  "cache: history store cursor not cached during eviction",
  "cache: history store table insert calls",
  "cache: history store table insert calls that returned restart",
  "cache: history store table key to be processed",
  "cache: history store table reads",
  "cache: history store table reads missed",
  "cache: history store table reads requiring squashed modifies",
  "cache: history store table resolved updates without timestamps that lose their durable "
  "timestamp",
  "cache: history store table truncation by rollback to stable to remove an unstable update",
  "cache: history store table truncation by rollback to stable to remove an update",
  "cache: history store table truncation to remove all the keys of a btree",
  "cache: history store table truncation to remove an update",
  "cache: history store table truncation to remove range of updates due to an update without a "
  "timestamp on data page",
  "cache: history store table truncation to remove range of updates due to key being removed from "
  "the data page during reconciliation",
  "cache: history store table truncations that would have happened in non-dryrun mode",
  "cache: history store table truncations to remove an unstable update that would have happened in "
  "non-dryrun mode",
  "cache: history store table truncations to remove an update that would have happened in "
  "non-dryrun mode",
  "cache: history store table update to be processed",
  "cache: history store table updates without timestamps fixed up by reinserting with the fixed "
  "timestamp",
  "cache: history store table writes requiring squashed modifies",
  "cache: in-memory page passed criteria to be split",
  "cache: in-memory page splits",
  "cache: in-memory page splits performed on ingest btree pages",
  "cache: internal page split blocked its eviction",
  "cache: internal pages evicted",
  "cache: internal pages read into cache",
  "cache: internal pages split during eviction",
  "cache: leaf pages read into cache",
  "cache: leaf pages split during eviction",
  "cache: locate a random in-mem ref by examining all entries on the root page",
  "cache: modified pages evicted",
  "cache: multi-block reconciliation blocked whilst checkpoint is running",
  "cache: number of internal pages read that had deltas attached",
  "cache: number of leaf pages read that had deltas attached",
  "cache: number of times dirty trigger was reached",
  "cache: number of times eviction trigger was reached",
  "cache: number of times updates trigger was reached",
  "cache: number of times when cas update the btree max_lsn failed",
  "cache: obsolete updates removed",
  "cache: overflow keys on a multiblock row-store page blocked its eviction",
  "cache: overflow pages read into cache",
  "cache: page eviction blocked due to materialization frontier",
  "cache: page eviction blocked in disaggregated storage as it can only be written by the next "
  "checkpoint",
  "cache: page split during eviction deepened the tree",
  "cache: page written requiring history store records",
  "cache: pages dirtied due to obsolete time window by eviction",
  "cache: pages evicted ahead of the page materialization frontier",
  "cache: pages read into cache",
  "cache: pages read into cache after truncate",
  "cache: pages read into cache after truncate in prepare state",
  "cache: pages read into cache by checkpoint",
  "cache: pages read into cache whose read buffer was trimmed to the page size",
  "cache: pages requested from the cache",
  "cache: pages requested from the cache due to pre-fetch",
  "cache: pages requested from the cache internal",
  "cache: pages requested from the cache leaf",
  "cache: pages requested from the history store",
  "cache: pages seen by eviction walk",
  "cache: pages with an unresolved multiblock split flagged by checkpoint to be evicted soon",
  "cache: pages with an unresolved multiblock split re-reconciled by checkpoint",
  "cache: pages written from cache",
  "cache: pages written requiring in-memory restoration due to checkpoint scrub",
  "cache: pages written requiring in-memory restoration due to invisible updates",
  "cache: pages written requiring in-memory restoration due to scrub eviction",
  "cache: precise checkpoint caused an eviction to be skipped because any dirty content needs to "
  "remain in cache",
  "cache: realizing in-memory split after reconciliation failed due to internal lock busy",
  "cache: recent modification of a page blocked its eviction",
  "cache: reconciled pages scrubbed and added back to the cache clean",
  "cache: reverse splits performed",
  "cache: reverse splits skipped because of VLCS namespace gap restrictions",
  "cache: shared history store cursor not cached during eviction",
  "cache: size of delta updates reconstructed on the base page",
  "cache: size of tombstones restored when reading a page",
  "cache: the number of times full update inserted to history store",
  "cache: the number of times reverse modify inserted to history store",
  "cache: tracked dirty bytes in the cache",
  "cache: tracked dirty internal page bytes in the cache",
  "cache: tracked dirty leaf page bytes in the cache",
  "cache: uncommitted truncate blocked page eviction",
  "cache: unmodified pages evicted",
  "cache_walk: Average difference between current eviction generation when the page was last "
  "considered",
  "cache_walk: Average on-disk page image size seen",
  "cache_walk: Average time in cache for pages that have been visited by the eviction server",
  "cache_walk: Average time in cache for pages that have not been visited by the eviction server",
  "cache_walk: Clean pages currently in cache",
  "cache_walk: Current eviction generation",
  "cache_walk: Dirty pages currently in cache",
  "cache_walk: Entries in the root page",
  "cache_walk: Internal pages currently in cache",
  "cache_walk: Leaf pages currently in cache",
  "cache_walk: Maximum difference between current eviction generation when the page was last "
  "considered",
  "cache_walk: Maximum page size seen",
  "cache_walk: Minimum on-disk page image size seen",
  "cache_walk: Number of pages never visited by eviction server",
  "cache_walk: On-disk page image sizes smaller than a single allocation unit",
  "cache_walk: Pages created in memory and never written",
  "cache_walk: Pages currently queued for eviction",
  "cache_walk: Pages that could not be queued for eviction",
  "cache_walk: Refs skipped during cache traversal",
  "cache_walk: Size of the root page",
  "cache_walk: Total number of pages currently in cache",
  "checkpoint-cleanup: internal pages whose deleted children were all still visible to some reader",
  "checkpoint-cleanup: pages added for eviction",
  "checkpoint-cleanup: pages dirtied due to obsolete time window",
  "checkpoint-cleanup: pages read into cache (reclaim_space)",
  "checkpoint-cleanup: pages read into cache due to obsolete time window",
  "checkpoint-cleanup: pages removed",
  "checkpoint-cleanup: pages skipped during tree walk",
  "checkpoint-cleanup: pages visited",
  "checkpoint: checkpoint has acquired a snapshot for its transaction",
  "compression: compressed page maximum internal page size prior to compression",
  "compression: compressed page maximum leaf page size prior to compression",
  "compression: page written to disk failed to compress",
  "compression: page written to disk was too small to compress",
  "compression: pages read from disk",
  "compression: pages read from disk with compression ratio greater than 64",
  "compression: pages read from disk with compression ratio smaller than  2",
  "compression: pages read from disk with compression ratio smaller than  4",
  "compression: pages read from disk with compression ratio smaller than  8",
  "compression: pages read from disk with compression ratio smaller than 16",
  "compression: pages read from disk with compression ratio smaller than 32",
  "compression: pages read from disk with compression ratio smaller than 64",
  "compression: pages written to disk",
  "compression: pages written to disk with compression ratio greater than 64",
  "compression: pages written to disk with compression ratio smaller than  2",
  "compression: pages written to disk with compression ratio smaller than  4",
  "compression: pages written to disk with compression ratio smaller than  8",
  "compression: pages written to disk with compression ratio smaller than 16",
  "compression: pages written to disk with compression ratio smaller than 32",
  "compression: pages written to disk with compression ratio smaller than 64",
  "cursor: Total number of deleted leaf pages skipped during tree walk",
  "cursor: Total number of entries skipped by cursor next calls",
  "cursor: Total number of entries skipped by cursor prev calls",
  "cursor: Total number of entries skipped to position the history store cursor",
  "cursor: Total number of in-memory deleted internal pages of a read-only btree skipped during "
  "tree walk",
  "cursor: Total number of in-memory deleted pages skipped during tree walk",
  "cursor: Total number of on-disk deleted internal pages skipped during tree walk",
  "cursor: Total number of on-disk deleted pages skipped during tree walk",
  "cursor: Total number of times a search near has exited due to prefix config",
  "cursor: Total number of times a tree walk waited for the page lock during the page skip check",
  "cursor: Total number of times cursor fails to temporarily release pinned page to encourage "
  "eviction of hot or large page",
  "cursor: Total number of times cursor temporarily releases pinned page to encourage eviction of "
  "hot or large page",
  "cursor: bulk loaded cursor insert calls",
  "cursor: cache cursors reuse count",
  "cursor: close calls that result in cache",
  "cursor: create calls",
  "cursor: cursor bound calls that return an error",
  "cursor: cursor bounds cleared from reset",
  "cursor: cursor bounds comparisons performed",
  "cursor: cursor bounds next called on an unpositioned cursor",
  "cursor: cursor bounds next early exit",
  "cursor: cursor bounds prev called on an unpositioned cursor",
  "cursor: cursor bounds prev early exit",
  "cursor: cursor bounds search early exit",
  "cursor: cursor bounds search near call repositioned cursor",
  "cursor: cursor cache calls that return an error",
  "cursor: cursor close calls that return an error",
  "cursor: cursor compare calls that return an error",
  "cursor: cursor equals calls that return an error",
  "cursor: cursor get key calls that return an error",
  "cursor: cursor get value calls that return an error",
  "cursor: cursor insert calls that return an error",
  "cursor: cursor largest key calls that return an error",
  "cursor: cursor modify calls that return an error",
  "cursor: cursor next calls that return an error",
  "cursor: cursor next calls that skip due to a globally visible history store tombstone",
  "cursor: cursor next calls that skip greater than 1 and fewer than 100 entries",
  "cursor: cursor next calls that skip greater than or equal to 100 entries",
  "cursor: cursor next random calls that return an error",
  "cursor: cursor next raw key value batch calls",
  "cursor: cursor next raw kv batch calls that return an error",
  "cursor: cursor prev calls that return an error",
  "cursor: cursor prev calls that skip due to a globally visible history store tombstone",
  "cursor: cursor prev calls that skip greater than or equal to 100 entries",
  "cursor: cursor prev calls that skip less than 100 entries",
  "cursor: cursor reconfigure calls that return an error",
  "cursor: cursor remove calls that return an error",
  "cursor: cursor reopen calls that return an error",
  "cursor: cursor reserve calls that return an error",
  "cursor: cursor reset calls that return an error",
  "cursor: cursor search calls that return an error",
  "cursor: cursor search near calls that return an error",
  "cursor: cursor update calls that return an error",
  "cursor: insert calls",
  "cursor: insert key and value bytes",
  "cursor: modify",
  "cursor: modify key and value bytes affected",
  "cursor: modify value bytes modified",
  "cursor: next calls",
  "cursor: number of memory allocations performed in service of cursor next raw key value batch",
  "cursor: number of results requested by callers of cursor next raw key value batch",
  "cursor: number of results returned by cursor next raw key value batch",
  "cursor: open cursor count",
  "cursor: open cursor time application (usecs)",
  "cursor: open cursor time internal (usecs)",
  "cursor: operation restarted",
  "cursor: prev calls",
  "cursor: range truncate fast-delete candidates in memory or busy",
  "cursor: range truncate fast-delete candidates rejected",
  "cursor: range truncate fast-delete pages",
  "cursor: range truncate fast-delete skipped, all entries already deleted",
  "cursor: range truncate internal page bytes newly dirtied",
  "cursor: range truncate internal pages newly dirtied",
  "cursor: remove calls",
  "cursor: remove key bytes removed",
  "cursor: reserve calls",
  "cursor: reset calls",
  "cursor: search calls",
  "cursor: search history store calls",
  "cursor: search near calls",
  "cursor: truncate calls",
  "cursor: update calls",
  "cursor: update key and value bytes",
  "cursor: update value size change",
  "cursor: writes rejected for exceeding the maximum disaggregated page size",
  "layered: Layered table cursor insert operations",
  "layered: Layered table cursor modify operations",
  "layered: Layered table cursor next operations",
  "layered: Layered table cursor next operations from the ingest btrees",
  "layered: Layered table cursor next operations from the stable btrees",
  "layered: Layered table cursor opens the stable btree for the first time",
  "layered: Layered table cursor prev operations",
  "layered: Layered table cursor prev operations from the ingest btrees",
  "layered: Layered table cursor prev operations from the stable btrees",
  "layered: Layered table cursor remove operations",
  "layered: Layered table cursor reopens the stable btree (role change or checkpoint advance)",
  "layered: Layered table cursor search near operations",
  "layered: Layered table cursor search near operations from the ingest btrees",
  "layered: Layered table cursor search near operations from the stable btrees",
  "layered: Layered table cursor search operations",
  "layered: Layered table cursor search operations from the ingest btrees",
  "layered: Layered table cursor search operations from the stable btrees",
  "layered: Layered table cursor stable open raced a checkpoint pickup",
  "layered: Layered table cursor stable open refused to preserve a transaction snapshot",
  "layered: Layered table cursor stable open retried after racing a step-down",
  "layered: Layered table cursor update operations",
  "layered: Layered table cursor walk restoration attempts after prepare conflicts",
  "layered: Layered table live stable open refused on a follower",
  "layered: Layered table stable values beginning with the tombstone byte sequence and ending with "
  "a non-tombstone byte",
  "layered: Layered table stable values beginning with the tombstone byte sequence and ending with "
  "a tombstone byte",
  "layered: Layered table stable values equal to the tombstone byte sequence",
  "layered: Layered table stable values equal to three tombstone bytes",
  "layered: checkpoints performed on this table by the layered table manager",
  "layered: cursor blind remove operations on a follower",
  "layered: cursor blind remove operations on a key already removed locally",
  "layered: disagg pick up checkpoints failed",
  "layered: disagg pick up checkpoints succeeded",
  "layered: follower truncate ingest tombstones written",
  "layered: how many log applications the layered table manager applied on this tree",
  "layered: how many log applications the layered table manager skipped on this tree",
  "layered: how many previously-applied LSNs the layered table manager skipped on this tree",
  "layered: the number of times the truncate list was searched",
  "layered: the number of times truncate list garbage collection ran with a valid prune timestamp",
  "layered: the number of truncate list entries removed by garbage collection",
  "layered: the number of truncate list entries walked during search",
  "layered: truncate list entries examined by garbage collection",
  "layered: truncate list entries inserted",
  "layered: truncate list entries removed by clearing",
  "layered: truncate list entries removed by transaction rollback",
  "layered: truncate list searches that completed with a matching range",
  "layered: truncate list searches that completed without a matching range",
  "layered: truncate list write conflicts",
  "reconciliation: VLCS pages explicitly reconciled as empty",
  "reconciliation: approximate byte size of timestamps in pages written",
  "reconciliation: approximate byte size of transaction IDs in pages written",
  "reconciliation: average length of delta chain on internal page with deltas",
  "reconciliation: average length of delta chain on leaf page with deltas",
  "reconciliation: changes since prior reconciliation (bucket 1) between 1 and 5",
  "reconciliation: changes since prior reconciliation (bucket 2) between 6 and 10",
  "reconciliation: changes since prior reconciliation (bucket 3) between 11 and 20",
  "reconciliation: changes since prior reconciliation (bucket 4) between 21 and 50",
  "reconciliation: changes since prior reconciliation (bucket 5) between 51 and 100",
  "reconciliation: changes since prior reconciliation (bucket 6) between 101 and 200",
  "reconciliation: changes since prior reconciliation (bucket 7) between 201 and 500",
  "reconciliation: changes since prior reconciliation (bucket 8) greater than 500",
  "reconciliation: cursor next/prev calls during HS wrapup search_near",
  "reconciliation: deleted child references discarded",
  "reconciliation: dictionary matches",
  "reconciliation: free page ID due to failed page replacement reconciliation in disagg",
  "reconciliation: full internal pages written instead of a page delta",
  "reconciliation: full internal pages written instead of a page delta for the shared history "
  "store",
  "reconciliation: full leaf pages written instead of a page delta",
  "reconciliation: full leaf pages written instead of a page delta for the shared history store",
  "reconciliation: ingest btree reconciliation keeps the aborted prepare updates",
  "reconciliation: internal page delta keys deleted",
  "reconciliation: internal page delta keys updated/inserted",
  "reconciliation: internal page deltas written",
  "reconciliation: internal page deltas written for the shared history store",
  "reconciliation: internal page key bytes discarded using suffix compression",
  "reconciliation: internal page multi-block writes",
  "reconciliation: leaf delta page key bytes discarded using prefix compression",
  "reconciliation: leaf full page key bytes discarded using prefix compression",
  "reconciliation: leaf page deltas written",
  "reconciliation: leaf page deltas written for the shared history store",
  "reconciliation: leaf page multi-block writes",
  "reconciliation: leaf-page overflow keys",
  "reconciliation: max deltas seen on internal page during reconciliation",
  "reconciliation: max deltas seen on leaf page during reconciliation",
  "reconciliation: maximum blocks required for a page",
  "reconciliation: number of keys that are garbage collected from the disk images in the ingest "
  "btrees for disaggregated storage",
  "reconciliation: number of keys that are garbage collected from the update chains in the ingest "
  "btrees for disaggregated storage",
  "reconciliation: overflow values written",
  "reconciliation: page deltas rejected because the delta chain would be larger than the maximum "
  "disaggregated write size",
  "reconciliation: page deltas rejected due to invalid page ID",
  "reconciliation: page deltas rejected due to max consecutive limit",
  "reconciliation: page deltas rejected due to multiblock reconciliation",
  "reconciliation: page deltas rejected due to non-single page in previous reconciliation",
  "reconciliation: page deltas rejected due to size threshold",
  "reconciliation: page deltas rejected due to too many keys removed from the disk image",
  "reconciliation: page deltas rejected due to zero entries",
  "reconciliation: page deltas rejected: build function returned false (disabled, in-memory split, "
  "or internal page constraints not met)",
  "reconciliation: page reconciliation calls",
  "reconciliation: page reconciliation calls for eviction",
  "reconciliation: page reconciliation calls for pages between 1 and 10MB",
  "reconciliation: page reconciliation calls for pages between 10 and 100MB",
  "reconciliation: page reconciliation calls for pages between 100MB and 1GB",
  "reconciliation: page reconciliation calls for pages over 1GB",
  "reconciliation: pages deleted",
  "reconciliation: pages eligible for delta generation",
  "reconciliation: pages written including an aggregated newest start durable timestamp",
  "reconciliation: pages written including an aggregated newest stop durable timestamp",
  "reconciliation: pages written including an aggregated newest stop timestamp",
  "reconciliation: pages written including an aggregated newest stop transaction ID",
  "reconciliation: pages written including an aggregated newest transaction ID",
  "reconciliation: pages written including an aggregated oldest start timestamp",
  "reconciliation: pages written including an aggregated prepare",
  "reconciliation: pages written including at least one prepare state",
  "reconciliation: pages written including at least one start durable timestamp",
  "reconciliation: pages written including at least one start timestamp",
  "reconciliation: pages written including at least one start transaction ID",
  "reconciliation: pages written including at least one stop durable timestamp",
  "reconciliation: pages written including at least one stop timestamp",
  "reconciliation: pages written including at least one stop transaction ID",
  "reconciliation: pages written with at least one internal page delta",
  "reconciliation: pages written with at least one leaf page delta",
  "reconciliation: records written including a prepare state",
  "reconciliation: records written including a start durable timestamp",
  "reconciliation: records written including a start timestamp",
  "reconciliation: records written including a start transaction ID",
  "reconciliation: records written including a stop durable timestamp",
  "reconciliation: records written including a stop timestamp",
  "reconciliation: records written including a stop transaction ID",
  "reconciliation: writes skipped in disaggregated storage",
  "session: object compaction",
  "transaction: a reader raced with a prepared transaction commit and skipped an update or updates",
  "transaction: number of times overflow removed value is read",
  "transaction: race to read prepared update retry",
  "transaction: rollback to stable applied btrees",
  "transaction: rollback to stable history store keys that would have been swept in non-dryrun "
  "mode",
  "transaction: rollback to stable history store records with stop timestamps older than newer "
  "records",
  "transaction: rollback to stable inconsistent checkpoint",
  "transaction: rollback to stable keys removed",
  "transaction: rollback to stable keys restored",
  "transaction: rollback to stable keys that would have been removed in non-dryrun mode",
  "transaction: rollback to stable keys that would have been restored in non-dryrun mode",
  "transaction: rollback to stable prepared fast truncations that would have been rolled back in "
  "non-dryrun mode",
  "transaction: rollback to stable restored tombstones from history store",
  "transaction: rollback to stable restored updates from history store",
  "transaction: rollback to stable rolled back prepared fast truncations",
  "transaction: rollback to stable skipped btrees",
  "transaction: rollback to stable skipping delete rle",
  "transaction: rollback to stable skipping stable rle",
  "transaction: rollback to stable sweeping history store keys",
  "transaction: rollback to stable tombstones from history store that would have been restored in "
  "non-dryrun mode",
  "transaction: rollback to stable updates from history store that would have been restored in "
  "non-dryrun mode",
  "transaction: rollback to stable updates removed from history store",
  "transaction: rollback to stable updates that would have been removed from history store in "
  "non-dryrun mode",
  "transaction: update conflicts",
};

int
__wt_stat_dsrc_desc(WT_CURSOR_STAT *cst, int slot, const char **p)
{
    WT_UNUSED(cst);
    *p = __stats_dsrc_desc[slot];
    return (0);
}

static const int __stats_dsrc_otel_counters[] = {
  WT_STAT_DSRC_CACHE_BYTES_READ,
  WT_STAT_DSRC_CACHE_BYTES_WRITE,
  WT_STAT_DSRC_CACHE_READ,
  WT_STAT_DSRC_CACHE_PAGES_REQUESTED,
  WT_STAT_DSRC_LAYERED_CURS_BLIND_REMOVE_FOLLOWER,
  WT_STAT_DSRC_LAYERED_CURS_BLIND_REMOVE_INGEST_DELETED,
};

static const int __stats_dsrc_otel_gauges[] = {
  WT_STAT_DSRC_CACHE_BYTES_INUSE,
  WT_STAT_DSRC_CACHE_BYTES_DIRTY,
};

static const int __stats_dsrc_otel_none[] = {
  WT_STAT_DSRC_AUTOCOMMIT_READONLY_RETRY,
  WT_STAT_DSRC_AUTOCOMMIT_UPDATE_RETRY,
  WT_STAT_DSRC_BACKUP_BLOCKS_COMPRESSED,
  WT_STAT_DSRC_BACKUP_BLOCKS_UNCOMPRESSED,
  WT_STAT_DSRC_DISAGG_BLOCK_HS_BYTE_READ,
  WT_STAT_DSRC_DISAGG_BLOCK_HS_BYTE_WRITE,
  WT_STAT_DSRC_DISAGG_BLOCK_GET,
  WT_STAT_DSRC_DISAGG_BLOCK_GET_COLD,
  WT_STAT_DSRC_DISAGG_BLOCK_HS_GET,
  WT_STAT_DSRC_DISAGG_BLOCK_PLH_PUT_FAILED,
  WT_STAT_DSRC_DISAGG_BLOCK_PAGE_DISCARD,
  WT_STAT_DSRC_DISAGG_BLOCK_PUT,
  WT_STAT_DSRC_DISAGG_BLOCK_PUT_COLD,
  WT_STAT_DSRC_DISAGG_BLOCK_HS_PUT,
  WT_STAT_DSRC_DISAGG_BLOCK_READ_AHEAD_FRONTIER,
  WT_STAT_DSRC_BLOCK_EXTENSION,
  WT_STAT_DSRC_BLOCK_ALLOC,
  WT_STAT_DSRC_BLOCK_FREE,
  WT_STAT_DSRC_BLOCK_CHECKPOINT_SIZE,
  WT_STAT_DSRC_ALLOCATION_SIZE,
  WT_STAT_DSRC_BLOCK_REUSE_BYTES,
  WT_STAT_DSRC_BLOCK_MAGIC,
  WT_STAT_DSRC_BLOCK_MAJOR,
  WT_STAT_DSRC_BLOCK_SIZE,
  WT_STAT_DSRC_BLOCK_MINOR,
  WT_STAT_DSRC_BTREE_SIZE_DELETED_KEY_BYTES,
  WT_STAT_DSRC_BTREE_SIZE_DELETED_KEY_COUNT,
  WT_STAT_DSRC_BTREE_SIZE_DELETED_VALUE_BYTES,
  WT_STAT_DSRC_BTREE_SIZE_DELETED_VALUE_COUNT,
  WT_STAT_DSRC_BTREE_SIZE_INTERNAL_BYTES,
  WT_STAT_DSRC_BTREE_SIZE_INTERNAL_PAGES,
  WT_STAT_DSRC_BTREE_SIZE_KEY_BYTES,
  WT_STAT_DSRC_BTREE_SIZE_KEY_COUNT,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_BYTES,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_0,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_1,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_2,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_3,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_4,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_5,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_6,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_7,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_8,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_BUCKETS,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_HIST_CEILING,
  WT_STAT_DSRC_BTREE_SIZE_LEAF_PAGES,
  WT_STAT_DSRC_BTREE_SIZE_OVERFLOW_BYTES,
  WT_STAT_DSRC_BTREE_SIZE_OVERFLOW_PAGES,
  WT_STAT_DSRC_BTREE_SIZE_NO_IMAGE_PAGES,
  WT_STAT_DSRC_BTREE_SIZE_VALUE_BYTES,
  WT_STAT_DSRC_BTREE_SIZE_VALUE_COUNT,
  WT_STAT_DSRC_BTREE_CHECKPOINT_GENERATION,
  WT_STAT_DSRC_BTREE_CLEAN_CHECKPOINT_TIMER,
  WT_STAT_DSRC_BTREE_COMPACT_PAGES_SELECTED_INMEM,
  WT_STAT_DSRC_BTREE_COMPACT_PAGES_REVIEWED,
  WT_STAT_DSRC_BTREE_COMPACT_PAGES_REWRITTEN,
  WT_STAT_DSRC_BTREE_COMPACT_PAGES_SKIPPED,
  WT_STAT_DSRC_BTREE_COMPACT_BYTES_REWRITTEN_EXPECTED,
  WT_STAT_DSRC_BTREE_COMPACT_PAGES_REWRITTEN_EXPECTED,
  WT_STAT_DSRC_BTREE_CHECKPOINT_PAGES_RECONCILED,
  WT_STAT_DSRC_BTREE_COMPACT_SKIPPED,
  WT_STAT_DSRC_BTREE_COLUMN_INTERNAL,
  WT_STAT_DSRC_BTREE_COLUMN_RLE,
  WT_STAT_DSRC_BTREE_COLUMN_DELETED,
  WT_STAT_DSRC_BTREE_COLUMN_VARIABLE,
  WT_STAT_DSRC_BTREE_FIXED_LEN,
  WT_STAT_DSRC_BTREE_MAXINTLPAGE,
  WT_STAT_DSRC_BTREE_MAXLEAFKEY,
  WT_STAT_DSRC_BTREE_MAXLEAFPAGE,
  WT_STAT_DSRC_BTREE_MAXLEAFVALUE,
  WT_STAT_DSRC_BTREE_MAXIMUM_DEPTH,
  WT_STAT_DSRC_BTREE_ENTRIES,
  WT_STAT_DSRC_BTREE_OBSOLETE_ONDISK_KV_BYTES,
  WT_STAT_DSRC_BTREE_OBSOLETE_ONDISK_KV_BYTES_MIXED,
  WT_STAT_DSRC_BTREE_OVERFLOW,
  WT_STAT_DSRC_BTREE_OBSOLETE_ONDISK_KV_ANALYZED,
  WT_STAT_DSRC_BTREE_OBSOLETE_ONDISK_KV_PAGES,
  WT_STAT_DSRC_BTREE_ROW_EMPTY_VALUES,
  WT_STAT_DSRC_BTREE_ROW_INTERNAL,
  WT_STAT_DSRC_BTREE_ROW_LEAF_AVG_ENTRIES,
  WT_STAT_DSRC_BTREE_ROW_LEAF,
  WT_STAT_DSRC_BTREE_ROW_LEAF_PAGES,
  WT_STAT_DSRC_BTREE_CHECKPOINT_RECONCILE_DURATION,
  WT_STAT_DSRC_CACHE_EVICTION_APP_THREADS_FILL_RATIO_LT_25,
  WT_STAT_DSRC_CACHE_EVICTION_APP_THREADS_FILL_RATIO_25_50,
  WT_STAT_DSRC_CACHE_EVICTION_APP_THREADS_FILL_RATIO_50_75,
  WT_STAT_DSRC_CACHE_EVICTION_APP_THREADS_FILL_RATIO_GT_75,
  WT_STAT_DSRC_CACHE_EVICTION_APP_THREADS_SKIP_UPDATES_DIRTY_PAGE,
  WT_STAT_DSRC_CACHE_BYTES_DIRTY_TOTAL,
  WT_STAT_DSRC_CACHE_READ_TRIMMED_BYTES,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_CHECKPOINT,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_CHECKPOINT_HS,
  WT_STAT_DSRC_CACHE_WRITE_RESTORE_SCRUB_SKIPPED_DIRTY,
  WT_STAT_DSRC_EVICTION_FAIL,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_DISAGG_DIRTY_INTERNAL_PAGE,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_NO_TS_CHECKPOINT_RACE_1,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_NO_TS_CHECKPOINT_RACE_2,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_NO_TS_CHECKPOINT_RACE_3,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_NO_TS_CHECKPOINT_RACE_4,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_REMOVE_HS_RACE_WITH_CHECKPOINT,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_NO_PROGRESS,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_PREFETCHED,
  WT_STAT_DSRC_CACHE_EVICTION_PAGES_QUEUED_UPDATES,
  WT_STAT_DSRC_CACHE_EVICTION_PAGES_QUEUED_CLEAN,
  WT_STAT_DSRC_CACHE_EVICTION_PAGES_QUEUED_DIRTY,
  WT_STAT_DSRC_CACHE_EVICTION_PAGES_SEEN_UPDATES,
  WT_STAT_DSRC_CACHE_EVICTION_PAGES_SEEN_CLEAN,
  WT_STAT_DSRC_CACHE_EVICTION_PAGES_SEEN_DIRTY,
  WT_STAT_DSRC_EVICTION_WALK_PASSES,
  WT_STAT_DSRC_CACHE_EVICTION_TARGET_PAGE_LT10,
  WT_STAT_DSRC_CACHE_EVICTION_TARGET_PAGE_LT32,
  WT_STAT_DSRC_CACHE_EVICTION_TARGET_PAGE_GE128,
  WT_STAT_DSRC_CACHE_EVICTION_TARGET_PAGE_LT64,
  WT_STAT_DSRC_CACHE_EVICTION_TARGET_PAGE_LT128,
  WT_STAT_DSRC_CACHE_EVICTION_TARGET_PAGE_REDUCED,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_PRUNE_TIMESTAMP,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_HAZARD,
  WT_STAT_DSRC_CACHE_EVICTION_HS_CURSOR_NOT_CACHED,
  WT_STAT_DSRC_CACHE_HS_INSERT,
  WT_STAT_DSRC_CACHE_HS_INSERT_RESTART,
  WT_STAT_DSRC_CACHE_HS_KEY_PROCESSED,
  WT_STAT_DSRC_CACHE_HS_READ,
  WT_STAT_DSRC_CACHE_HS_READ_MISS,
  WT_STAT_DSRC_CACHE_HS_READ_SQUASH,
  WT_STAT_DSRC_CACHE_HS_ORDER_LOSE_DURABLE_TIMESTAMP,
  WT_STAT_DSRC_CACHE_HS_KEY_TRUNCATE_RTS_UNSTABLE,
  WT_STAT_DSRC_CACHE_HS_KEY_TRUNCATE_RTS,
  WT_STAT_DSRC_CACHE_HS_BTREE_TRUNCATE,
  WT_STAT_DSRC_CACHE_HS_KEY_TRUNCATE,
  WT_STAT_DSRC_CACHE_HS_ORDER_REMOVE,
  WT_STAT_DSRC_CACHE_HS_KEY_TRUNCATE_ONPAGE_REMOVAL,
  WT_STAT_DSRC_CACHE_HS_BTREE_TRUNCATE_DRYRUN,
  WT_STAT_DSRC_CACHE_HS_KEY_TRUNCATE_RTS_UNSTABLE_DRYRUN,
  WT_STAT_DSRC_CACHE_HS_KEY_TRUNCATE_RTS_DRYRUN,
  WT_STAT_DSRC_CACHE_HS_UPDATE_PROCESSED,
  WT_STAT_DSRC_CACHE_HS_ORDER_REINSERT,
  WT_STAT_DSRC_CACHE_HS_WRITE_SQUASH,
  WT_STAT_DSRC_CACHE_INMEM_SPLITTABLE,
  WT_STAT_DSRC_CACHE_INMEM_SPLIT,
  WT_STAT_DSRC_CACHE_INMEM_SPLIT_INGEST,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_INTERNAL_PAGE_SPLIT,
  WT_STAT_DSRC_CACHE_EVICTION_INTERNAL,
  WT_STAT_DSRC_CACHE_READ_INTERNAL,
  WT_STAT_DSRC_CACHE_EVICTION_SPLIT_INTERNAL,
  WT_STAT_DSRC_CACHE_READ_LEAF,
  WT_STAT_DSRC_CACHE_EVICTION_SPLIT_LEAF,
  WT_STAT_DSRC_CACHE_EVICTION_RANDOM_SAMPLE_INMEM_ROOT,
  WT_STAT_DSRC_CACHE_EVICTION_DIRTY,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_MULTI_BLOCK_RECONCILIATION_DURING_CHECKPOINT,
  WT_STAT_DSRC_CACHE_READ_INTERNAL_DELTA,
  WT_STAT_DSRC_CACHE_READ_LEAF_DELTA,
  WT_STAT_DSRC_CACHE_EVICTION_TRIGGER_DIRTY_REACHED,
  WT_STAT_DSRC_CACHE_EVICTION_TRIGGER_REACHED,
  WT_STAT_DSRC_CACHE_EVICTION_TRIGGER_UPDATES_REACHED,
  WT_STAT_DSRC_CACHE_CAS_BTREE_MAX_LSN_RACE,
  WT_STAT_DSRC_CACHE_OBSOLETE_UPDATES_REMOVED,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_OVERFLOW_KEYS,
  WT_STAT_DSRC_CACHE_READ_OVERFLOW,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_MATERIALIZATION,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_DISAGG_NEXT_CHECKPOINT,
  WT_STAT_DSRC_CACHE_EVICTION_DEEPEN,
  WT_STAT_DSRC_CACHE_WRITE_HS,
  WT_STAT_DSRC_CACHE_EVICTION_DIRTY_OBSOLETE_TW,
  WT_STAT_DSRC_CACHE_EVICTION_AHEAD_OF_LAST_MATERIALIZED_LSN,
  WT_STAT_DSRC_CACHE_READ_DELETED,
  WT_STAT_DSRC_CACHE_READ_DELETED_PREPARED,
  WT_STAT_DSRC_CACHE_READ_CHECKPOINT,
  WT_STAT_DSRC_CACHE_READ_TRIMMED,
  WT_STAT_DSRC_CACHE_PAGES_PREFETCH,
  WT_STAT_DSRC_CACHE_PAGES_REQUESTED_INTERNAL,
  WT_STAT_DSRC_CACHE_PAGES_REQUESTED_LEAF,
  WT_STAT_DSRC_CACHE_PAGES_REQUESTED_HS,
  WT_STAT_DSRC_CACHE_EVICTION_PAGES_SEEN,
  WT_STAT_DSRC_CACHE_EVICTION_MULTIBLOCK_CHECKPOINT_FLAGGED,
  WT_STAT_DSRC_CACHE_EVICTION_MULTIBLOCK_SPLIT_RE_RECONCILED,
  WT_STAT_DSRC_CACHE_WRITE,
  WT_STAT_DSRC_CACHE_WRITE_RESTORE_SCRUB_CHECKPOINT,
  WT_STAT_DSRC_CACHE_WRITE_RESTORE_INVISIBLE,
  WT_STAT_DSRC_CACHE_WRITE_RESTORE_SCRUB,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_PRECISE_CHECKPOINT,
  WT_STAT_DSRC_CACHE_EVICT_SPLIT_FAILED_LOCK,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_RECENTLY_MODIFIED,
  WT_STAT_DSRC_CACHE_SCRUB_RESTORE,
  WT_STAT_DSRC_CACHE_REVERSE_SPLITS,
  WT_STAT_DSRC_CACHE_REVERSE_SPLITS_SKIPPED_VLCS,
  WT_STAT_DSRC_CACHE_EVICTION_HS_SHARED_CURSOR_NOT_CACHED,
  WT_STAT_DSRC_CACHE_READ_DELTA_UPDATES,
  WT_STAT_DSRC_CACHE_READ_RESTORED_TOMBSTONE_BYTES,
  WT_STAT_DSRC_CACHE_HS_INSERT_FULL_UPDATE,
  WT_STAT_DSRC_CACHE_HS_INSERT_REVERSE_MODIFY,
  WT_STAT_DSRC_CACHE_BYTES_DIRTY_INTERNAL,
  WT_STAT_DSRC_CACHE_BYTES_DIRTY_LEAF,
  WT_STAT_DSRC_CACHE_EVICTION_BLOCKED_UNCOMMITTED_TRUNCATE,
  WT_STAT_DSRC_CACHE_EVICTION_CLEAN,
  WT_STAT_DSRC_CACHE_STATE_GEN_AVG_GAP,
  WT_STAT_DSRC_CACHE_STATE_AVG_WRITTEN_SIZE,
  WT_STAT_DSRC_CACHE_STATE_AVG_VISITED_AGE,
  WT_STAT_DSRC_CACHE_STATE_AVG_UNVISITED_AGE,
  WT_STAT_DSRC_CACHE_STATE_PAGES_CLEAN,
  WT_STAT_DSRC_CACHE_STATE_GEN_CURRENT,
  WT_STAT_DSRC_CACHE_STATE_PAGES_DIRTY,
  WT_STAT_DSRC_CACHE_STATE_ROOT_ENTRIES,
  WT_STAT_DSRC_CACHE_STATE_PAGES_INTERNAL,
  WT_STAT_DSRC_CACHE_STATE_PAGES_LEAF,
  WT_STAT_DSRC_CACHE_STATE_GEN_MAX_GAP,
  WT_STAT_DSRC_CACHE_STATE_MAX_PAGESIZE,
  WT_STAT_DSRC_CACHE_STATE_MIN_WRITTEN_SIZE,
  WT_STAT_DSRC_CACHE_STATE_UNVISITED_COUNT,
  WT_STAT_DSRC_CACHE_STATE_SMALLER_ALLOC_SIZE,
  WT_STAT_DSRC_CACHE_STATE_MEMORY,
  WT_STAT_DSRC_CACHE_STATE_QUEUED,
  WT_STAT_DSRC_CACHE_STATE_NOT_QUEUEABLE,
  WT_STAT_DSRC_CACHE_STATE_REFS_SKIPPED,
  WT_STAT_DSRC_CACHE_STATE_ROOT_SIZE,
  WT_STAT_DSRC_CACHE_STATE_PAGES,
  WT_STAT_DSRC_CHECKPOINT_CLEANUP_PAGES_DELETED_NOT_VISIBLE_ALL,
  WT_STAT_DSRC_CHECKPOINT_CLEANUP_PAGES_EVICT,
  WT_STAT_DSRC_CHECKPOINT_CLEANUP_PAGES_OBSOLETE_TW,
  WT_STAT_DSRC_CHECKPOINT_CLEANUP_PAGES_READ_RECLAIM_SPACE,
  WT_STAT_DSRC_CHECKPOINT_CLEANUP_PAGES_READ_OBSOLETE_TW,
  WT_STAT_DSRC_CHECKPOINT_CLEANUP_PAGES_REMOVED,
  WT_STAT_DSRC_CHECKPOINT_CLEANUP_PAGES_WALK_SKIPPED,
  WT_STAT_DSRC_CHECKPOINT_CLEANUP_PAGES_VISITED,
  WT_STAT_DSRC_CHECKPOINT_SNAPSHOT_ACQUIRED,
  WT_STAT_DSRC_COMPRESS_PRECOMP_INTL_MAX_PAGE_SIZE,
  WT_STAT_DSRC_COMPRESS_PRECOMP_LEAF_MAX_PAGE_SIZE,
  WT_STAT_DSRC_COMPRESS_WRITE_FAIL,
  WT_STAT_DSRC_COMPRESS_WRITE_TOO_SMALL,
  WT_STAT_DSRC_COMPRESS_READ,
  WT_STAT_DSRC_COMPRESS_READ_RATIO_HIST_MAX,
  WT_STAT_DSRC_COMPRESS_READ_RATIO_HIST_2,
  WT_STAT_DSRC_COMPRESS_READ_RATIO_HIST_4,
  WT_STAT_DSRC_COMPRESS_READ_RATIO_HIST_8,
  WT_STAT_DSRC_COMPRESS_READ_RATIO_HIST_16,
  WT_STAT_DSRC_COMPRESS_READ_RATIO_HIST_32,
  WT_STAT_DSRC_COMPRESS_READ_RATIO_HIST_64,
  WT_STAT_DSRC_COMPRESS_WRITE,
  WT_STAT_DSRC_COMPRESS_WRITE_RATIO_HIST_MAX,
  WT_STAT_DSRC_COMPRESS_WRITE_RATIO_HIST_2,
  WT_STAT_DSRC_COMPRESS_WRITE_RATIO_HIST_4,
  WT_STAT_DSRC_COMPRESS_WRITE_RATIO_HIST_8,
  WT_STAT_DSRC_COMPRESS_WRITE_RATIO_HIST_16,
  WT_STAT_DSRC_COMPRESS_WRITE_RATIO_HIST_32,
  WT_STAT_DSRC_COMPRESS_WRITE_RATIO_HIST_64,
  WT_STAT_DSRC_CURSOR_TREE_WALK_DEL_LEAF_PAGE_SKIP,
  WT_STAT_DSRC_CURSOR_NEXT_SKIP_TOTAL,
  WT_STAT_DSRC_CURSOR_PREV_SKIP_TOTAL,
  WT_STAT_DSRC_CURSOR_SKIP_HS_CUR_POSITION,
  WT_STAT_DSRC_CURSOR_TREE_WALK_READ_ONLY_DEL_INTERNAL_PAGE_SKIP,
  WT_STAT_DSRC_CURSOR_TREE_WALK_INMEM_DEL_PAGE_SKIP,
  WT_STAT_DSRC_CURSOR_TREE_WALK_ONDISK_DEL_INTERNAL_PAGE_SKIP,
  WT_STAT_DSRC_CURSOR_TREE_WALK_ONDISK_DEL_PAGE_SKIP,
  WT_STAT_DSRC_CURSOR_SEARCH_NEAR_PREFIX_FAST_PATHS,
  WT_STAT_DSRC_CURSOR_TREE_WALK_SKIP_LOCK_CONTENDED,
  WT_STAT_DSRC_CURSOR_REPOSITION_FAILED,
  WT_STAT_DSRC_CURSOR_REPOSITION,
  WT_STAT_DSRC_CURSOR_INSERT_BULK,
  WT_STAT_DSRC_CURSOR_REOPEN,
  WT_STAT_DSRC_CURSOR_CACHE,
  WT_STAT_DSRC_CURSOR_CREATE,
  WT_STAT_DSRC_CURSOR_BOUND_ERROR,
  WT_STAT_DSRC_CURSOR_BOUNDS_RESET,
  WT_STAT_DSRC_CURSOR_BOUNDS_COMPARISONS,
  WT_STAT_DSRC_CURSOR_BOUNDS_NEXT_UNPOSITIONED,
  WT_STAT_DSRC_CURSOR_BOUNDS_NEXT_EARLY_EXIT,
  WT_STAT_DSRC_CURSOR_BOUNDS_PREV_UNPOSITIONED,
  WT_STAT_DSRC_CURSOR_BOUNDS_PREV_EARLY_EXIT,
  WT_STAT_DSRC_CURSOR_BOUNDS_SEARCH_EARLY_EXIT,
  WT_STAT_DSRC_CURSOR_BOUNDS_SEARCH_NEAR_REPOSITIONED_CURSOR,
  WT_STAT_DSRC_CURSOR_CACHE_ERROR,
  WT_STAT_DSRC_CURSOR_CLOSE_ERROR,
  WT_STAT_DSRC_CURSOR_COMPARE_ERROR,
  WT_STAT_DSRC_CURSOR_EQUALS_ERROR,
  WT_STAT_DSRC_CURSOR_GET_KEY_ERROR,
  WT_STAT_DSRC_CURSOR_GET_VALUE_ERROR,
  WT_STAT_DSRC_CURSOR_INSERT_ERROR,
  WT_STAT_DSRC_CURSOR_LARGEST_KEY_ERROR,
  WT_STAT_DSRC_CURSOR_MODIFY_ERROR,
  WT_STAT_DSRC_CURSOR_NEXT_ERROR,
  WT_STAT_DSRC_CURSOR_NEXT_HS_TOMBSTONE,
  WT_STAT_DSRC_CURSOR_NEXT_SKIP_LT_100,
  WT_STAT_DSRC_CURSOR_NEXT_SKIP_GE_100,
  WT_STAT_DSRC_CURSOR_NEXT_RANDOM_ERROR,
  WT_STAT_DSRC_CURSOR_NEXT_RAW_KV_BATCH,
  WT_STAT_DSRC_CURSOR_NEXT_RAW_KV_BATCH_ERROR,
  WT_STAT_DSRC_CURSOR_PREV_ERROR,
  WT_STAT_DSRC_CURSOR_PREV_HS_TOMBSTONE,
  WT_STAT_DSRC_CURSOR_PREV_SKIP_GE_100,
  WT_STAT_DSRC_CURSOR_PREV_SKIP_LT_100,
  WT_STAT_DSRC_CURSOR_RECONFIGURE_ERROR,
  WT_STAT_DSRC_CURSOR_REMOVE_ERROR,
  WT_STAT_DSRC_CURSOR_REOPEN_ERROR,
  WT_STAT_DSRC_CURSOR_RESERVE_ERROR,
  WT_STAT_DSRC_CURSOR_RESET_ERROR,
  WT_STAT_DSRC_CURSOR_SEARCH_ERROR,
  WT_STAT_DSRC_CURSOR_SEARCH_NEAR_ERROR,
  WT_STAT_DSRC_CURSOR_UPDATE_ERROR,
  WT_STAT_DSRC_CURSOR_INSERT,
  WT_STAT_DSRC_CURSOR_INSERT_BYTES,
  WT_STAT_DSRC_CURSOR_MODIFY,
  WT_STAT_DSRC_CURSOR_MODIFY_BYTES,
  WT_STAT_DSRC_CURSOR_MODIFY_BYTES_TOUCH,
  WT_STAT_DSRC_CURSOR_NEXT,
  WT_STAT_DSRC_CURSOR_NEXT_RAW_KV_BATCH_ALLOCATIONS,
  WT_STAT_DSRC_CURSOR_NEXT_RAW_KV_BATCH_REQUESTED,
  WT_STAT_DSRC_CURSOR_NEXT_RAW_KV_BATCH_RESULT,
  WT_STAT_DSRC_CURSOR_OPEN_COUNT,
  WT_STAT_DSRC_CURSOR_OPEN_TIME_USER_USECS,
  WT_STAT_DSRC_CURSOR_OPEN_TIME_INTERNAL_USECS,
  WT_STAT_DSRC_CURSOR_RESTART,
  WT_STAT_DSRC_CURSOR_PREV,
  WT_STAT_DSRC_CURSOR_TRUNCATE_FAST_DELETE_FALLBACK_IN_MEMORY,
  WT_STAT_DSRC_CURSOR_TRUNCATE_FAST_DELETE_FALLBACK_PAGES,
  WT_STAT_DSRC_CURSOR_TRUNCATE_FAST_DELETE_PAGES,
  WT_STAT_DSRC_CURSOR_TRUNCATE_FAST_DELETE_PAGES_SKIPPED_ALREADY_DELETED,
  WT_STAT_DSRC_CURSOR_TRUNCATE_INTERNAL_BYTES_DIRTIED,
  WT_STAT_DSRC_CURSOR_TRUNCATE_INTERNAL_PAGES_DIRTIED,
  WT_STAT_DSRC_CURSOR_REMOVE,
  WT_STAT_DSRC_CURSOR_REMOVE_BYTES,
  WT_STAT_DSRC_CURSOR_RESERVE,
  WT_STAT_DSRC_CURSOR_RESET,
  WT_STAT_DSRC_CURSOR_SEARCH,
  WT_STAT_DSRC_CURSOR_SEARCH_HS,
  WT_STAT_DSRC_CURSOR_SEARCH_NEAR,
  WT_STAT_DSRC_CURSOR_TRUNCATE,
  WT_STAT_DSRC_CURSOR_UPDATE,
  WT_STAT_DSRC_CURSOR_UPDATE_BYTES,
  WT_STAT_DSRC_CURSOR_UPDATE_BYTES_CHANGED,
  WT_STAT_DSRC_CURSOR_WRITE_EXCEEDS_DISAGG_PAGE_LIMIT,
  WT_STAT_DSRC_LAYERED_CURS_INSERT,
  WT_STAT_DSRC_LAYERED_CURS_MODIFY,
  WT_STAT_DSRC_LAYERED_CURS_NEXT,
  WT_STAT_DSRC_LAYERED_CURS_NEXT_INGEST,
  WT_STAT_DSRC_LAYERED_CURS_NEXT_STABLE,
  WT_STAT_DSRC_LAYERED_CURS_OPEN_STABLE,
  WT_STAT_DSRC_LAYERED_CURS_PREV,
  WT_STAT_DSRC_LAYERED_CURS_PREV_INGEST,
  WT_STAT_DSRC_LAYERED_CURS_PREV_STABLE,
  WT_STAT_DSRC_LAYERED_CURS_REMOVE,
  WT_STAT_DSRC_LAYERED_CURS_REOPEN_STABLE,
  WT_STAT_DSRC_LAYERED_CURS_SEARCH_NEAR,
  WT_STAT_DSRC_LAYERED_CURS_SEARCH_NEAR_INGEST,
  WT_STAT_DSRC_LAYERED_CURS_SEARCH_NEAR_STABLE,
  WT_STAT_DSRC_LAYERED_CURS_SEARCH,
  WT_STAT_DSRC_LAYERED_CURS_SEARCH_INGEST,
  WT_STAT_DSRC_LAYERED_CURS_SEARCH_STABLE,
  WT_STAT_DSRC_LAYERED_CURS_OPEN_STABLE_CKPT_PICKUP_RACE,
  WT_STAT_DSRC_LAYERED_CURS_OPEN_STABLE_REFUSED,
  WT_STAT_DSRC_LAYERED_CURS_OPEN_STABLE_STEPDOWN_RACE,
  WT_STAT_DSRC_LAYERED_CURS_UPDATE,
  WT_STAT_DSRC_LAYERED_CURS_RESTORE_WALK,
  WT_STAT_DSRC_LAYERED_STABLE_LIVE_OPEN_REFUSED,
  WT_STAT_DSRC_LAYERED_CURS_STABLE_VALUE_TOMBSTONE_PREFIX,
  WT_STAT_DSRC_LAYERED_CURS_STABLE_VALUE_TOMBSTONE_SUFFIX,
  WT_STAT_DSRC_LAYERED_CURS_STABLE_VALUE_TOMBSTONE,
  WT_STAT_DSRC_LAYERED_CURS_STABLE_VALUE_TOMBSTONE_X3,
  WT_STAT_DSRC_LAYERED_TABLE_MANAGER_CHECKPOINTS,
  WT_STAT_DSRC_LAYERED_TABLE_MANAGER_CHECKPOINTS_DISAGG_PICK_UP_FAILED,
  WT_STAT_DSRC_LAYERED_TABLE_MANAGER_CHECKPOINTS_DISAGG_PICK_UP_SUCCEED,
  WT_STAT_DSRC_LAYERED_TRUNCATE_INGEST_TOMBSTONES_WRITTEN,
  WT_STAT_DSRC_LAYERED_TABLE_MANAGER_LOGOPS_APPLIED,
  WT_STAT_DSRC_LAYERED_TABLE_MANAGER_LOGOPS_SKIPPED,
  WT_STAT_DSRC_LAYERED_TABLE_MANAGER_SKIP_LSN,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_SEARCH_CALLS,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_GC_RUNS,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_GC_ENTRIES_REMOVED,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_SEARCH_ENTRIES_WALKED,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_GC_ENTRIES_EXAMINED,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_ENTRIES_INSERTED,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_CLEAR_ENTRIES_REMOVED,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_ROLLBACK_ENTRIES_REMOVED,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_SEARCH_HITS,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_SEARCH_MISSES,
  WT_STAT_DSRC_LAYERED_TRUNCATE_LIST_WRITE_CONFLICTS,
  WT_STAT_DSRC_REC_VLCS_EMPTIED_PAGES,
  WT_STAT_DSRC_REC_TIME_WINDOW_BYTES_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_BYTES_TXN,
  WT_STAT_DSRC_REC_AVERAGE_INTERNAL_PAGE_DELTA_CHAIN_LENGTH,
  WT_STAT_DSRC_REC_AVERAGE_LEAF_PAGE_DELTA_CHAIN_LENGTH,
  WT_STAT_DSRC_REC_PAGE_MODS_LE5,
  WT_STAT_DSRC_REC_PAGE_MODS_LE10,
  WT_STAT_DSRC_REC_PAGE_MODS_LE20,
  WT_STAT_DSRC_REC_PAGE_MODS_LE50,
  WT_STAT_DSRC_REC_PAGE_MODS_LE100,
  WT_STAT_DSRC_REC_PAGE_MODS_LE200,
  WT_STAT_DSRC_REC_PAGE_MODS_LE500,
  WT_STAT_DSRC_REC_PAGE_MODS_GT500,
  WT_STAT_DSRC_REC_HS_WRAPUP_NEXT_PREV_CALLS,
  WT_STAT_DSRC_REC_DELETED_REF_DISCARDED,
  WT_STAT_DSRC_REC_DICTIONARY,
  WT_STAT_DSRC_REC_FREE_PAGE_ID_DUE_TO_FAILED_REPLACEMENT_RECONCILIATION,
  WT_STAT_DSRC_REC_PAGE_FULL_IMAGE_INTERNAL,
  WT_STAT_DSRC_REC_PAGE_FULL_IMAGE_SHARED_HS_INTERNAL,
  WT_STAT_DSRC_REC_PAGE_FULL_IMAGE_LEAF,
  WT_STAT_DSRC_REC_PAGE_FULL_IMAGE_SHARED_HS_LEAF,
  WT_STAT_DSRC_REC_INGEST_KEEP_PREPARE_ROLLBACK,
  WT_STAT_DSRC_REC_PAGE_DELTA_INTERNAL_KEY_DELETED,
  WT_STAT_DSRC_REC_PAGE_DELTA_INTERNAL_KEY_UPDATED,
  WT_STAT_DSRC_REC_PAGE_DELTA_INTERNAL,
  WT_STAT_DSRC_REC_PAGE_DELTA_SHARED_HS_INTERNAL,
  WT_STAT_DSRC_REC_SUFFIX_COMPRESSION,
  WT_STAT_DSRC_REC_MULTIBLOCK_INTERNAL,
  WT_STAT_DSRC_REC_PREFIX_COMPRESSION_DELTA,
  WT_STAT_DSRC_REC_PREFIX_COMPRESSION_FULL,
  WT_STAT_DSRC_REC_PAGE_DELTA_LEAF,
  WT_STAT_DSRC_REC_PAGE_DELTA_SHARED_HS_LEAF,
  WT_STAT_DSRC_REC_MULTIBLOCK_LEAF,
  WT_STAT_DSRC_REC_OVERFLOW_KEY_LEAF,
  WT_STAT_DSRC_REC_MAX_INTERNAL_PAGE_DELTAS,
  WT_STAT_DSRC_REC_MAX_LEAF_PAGE_DELTAS,
  WT_STAT_DSRC_REC_MULTIBLOCK_MAX,
  WT_STAT_DSRC_REC_INGEST_GARBAGE_COLLECTION_KEYS_DISK_IMAGE,
  WT_STAT_DSRC_REC_INGEST_GARBAGE_COLLECTION_KEYS_UPDATE_CHAIN,
  WT_STAT_DSRC_REC_OVERFLOW_VALUE,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_CHAIN_SIZE,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_INVALID_PAGE_ID,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_MAX_CONSECUTIVE_EXCEEDED,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_MULTIBLOCK,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_NON_SINGLE_PAGE,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_SIZE_THRESHOLD,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_DELETE_THRESHOLD,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_ZERO_ENTRIES,
  WT_STAT_DSRC_REC_PAGE_DELTA_REJECTED_BUILD_FAILED,
  WT_STAT_DSRC_REC_PAGES,
  WT_STAT_DSRC_REC_PAGES_EVICTION,
  WT_STAT_DSRC_REC_PAGES_SIZE_1MB_TO_10MB,
  WT_STAT_DSRC_REC_PAGES_SIZE_10MB_TO_100MB,
  WT_STAT_DSRC_REC_PAGES_SIZE_100MB_TO_1GB,
  WT_STAT_DSRC_REC_PAGES_SIZE_1GB_PLUS,
  WT_STAT_DSRC_REC_PAGE_DELETE,
  WT_STAT_DSRC_REC_PAGE_DELTA_ELIGIBLE,
  WT_STAT_DSRC_REC_TIME_AGGR_NEWEST_START_DURABLE_TS,
  WT_STAT_DSRC_REC_TIME_AGGR_NEWEST_STOP_DURABLE_TS,
  WT_STAT_DSRC_REC_TIME_AGGR_NEWEST_STOP_TS,
  WT_STAT_DSRC_REC_TIME_AGGR_NEWEST_STOP_TXN,
  WT_STAT_DSRC_REC_TIME_AGGR_NEWEST_TXN,
  WT_STAT_DSRC_REC_TIME_AGGR_OLDEST_START_TS,
  WT_STAT_DSRC_REC_TIME_AGGR_PREPARED,
  WT_STAT_DSRC_REC_TIME_WINDOW_PAGES_PREPARED,
  WT_STAT_DSRC_REC_TIME_WINDOW_PAGES_DURABLE_START_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_PAGES_START_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_PAGES_START_TXN,
  WT_STAT_DSRC_REC_TIME_WINDOW_PAGES_DURABLE_STOP_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_PAGES_STOP_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_PAGES_STOP_TXN,
  WT_STAT_DSRC_REC_PAGES_WITH_INTERNAL_DELTAS,
  WT_STAT_DSRC_REC_PAGES_WITH_LEAF_DELTAS,
  WT_STAT_DSRC_REC_TIME_WINDOW_PREPARED,
  WT_STAT_DSRC_REC_TIME_WINDOW_DURABLE_START_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_START_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_START_TXN,
  WT_STAT_DSRC_REC_TIME_WINDOW_DURABLE_STOP_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_STOP_TS,
  WT_STAT_DSRC_REC_TIME_WINDOW_STOP_TXN,
  WT_STAT_DSRC_REC_SKIP_WRITE,
  WT_STAT_DSRC_SESSION_COMPACT,
  WT_STAT_DSRC_TXN_READ_RACE_PREPARE_COMMIT,
  WT_STAT_DSRC_TXN_READ_OVERFLOW_REMOVE,
  WT_STAT_DSRC_TXN_READ_RACE_PREPARE_UPDATE,
  WT_STAT_DSRC_TXN_RTS_BTREES_APPLIED,
  WT_STAT_DSRC_TXN_RTS_SWEEP_HS_KEYS_DRYRUN,
  WT_STAT_DSRC_TXN_RTS_HS_STOP_OLDER_THAN_NEWER_START,
  WT_STAT_DSRC_TXN_RTS_INCONSISTENT_CKPT,
  WT_STAT_DSRC_TXN_RTS_KEYS_REMOVED,
  WT_STAT_DSRC_TXN_RTS_KEYS_RESTORED,
  WT_STAT_DSRC_TXN_RTS_KEYS_REMOVED_DRYRUN,
  WT_STAT_DSRC_TXN_RTS_KEYS_RESTORED_DRYRUN,
  WT_STAT_DSRC_TXN_RTS_PREPARED_FAST_TRUNCATE_DRYRUN,
  WT_STAT_DSRC_TXN_RTS_HS_RESTORE_TOMBSTONES,
  WT_STAT_DSRC_TXN_RTS_HS_RESTORE_UPDATES,
  WT_STAT_DSRC_TXN_RTS_PREPARED_FAST_TRUNCATE,
  WT_STAT_DSRC_TXN_RTS_BTREES_SKIPPED,
  WT_STAT_DSRC_TXN_RTS_DELETE_RLE_SKIPPED,
  WT_STAT_DSRC_TXN_RTS_STABLE_RLE_SKIPPED,
  WT_STAT_DSRC_TXN_RTS_SWEEP_HS_KEYS,
  WT_STAT_DSRC_TXN_RTS_HS_RESTORE_TOMBSTONES_DRYRUN,
  WT_STAT_DSRC_TXN_RTS_HS_RESTORE_UPDATES_DRYRUN,
  WT_STAT_DSRC_TXN_RTS_HS_REMOVED,
  WT_STAT_DSRC_TXN_RTS_HS_REMOVED_DRYRUN,
  WT_STAT_DSRC_TXN_UPDATE_CONFLICT,
};

int
__wt_stat_dsrc_otel_keys(uint32_t otel_flag, const int **keysp, u_int *countp)
{
    switch (otel_flag) {
    case WT_STAT_OTEL_COUNTERS:
        *keysp = __stats_dsrc_otel_counters;
        *countp = WT_ELEMENTS(__stats_dsrc_otel_counters);
        break;
    case WT_STAT_OTEL_GAUGES:
        *keysp = __stats_dsrc_otel_gauges;
        *countp = WT_ELEMENTS(__stats_dsrc_otel_gauges);
        break;
    case WT_STAT_OTEL_HISTOGRAMS:
        *keysp = NULL;
        *countp = 0;
        break;
    case WT_STAT_OTEL_NONE:
        *keysp = __stats_dsrc_otel_none;
        *countp = WT_ELEMENTS(__stats_dsrc_otel_none);
        break;
    default:
        return (EINVAL);
    }
    return (0);
}

void
__wt_stat_dsrc_init_single(WT_DSRC_STATS *stats)
{
    memset(stats, 0, sizeof(*stats));
}

int
__wt_stat_dsrc_init(WT_SESSION_IMPL *session, WT_DATA_HANDLE *handle)
{
    int i;

    WT_RET(__wt_calloc(session, (size_t)WT_STAT_DSRC_COUNTER_SLOTS, sizeof(*handle->stat_array),
      &handle->stat_array));

    for (i = 0; i < WT_STAT_DSRC_COUNTER_SLOTS; ++i) {
        handle->stats[i] = &handle->stat_array[i];
        __wt_stat_dsrc_init_single(handle->stats[i]);
    }
    return (0);
}

void
__wt_stat_dsrc_discard(WT_SESSION_IMPL *session, WT_DATA_HANDLE *handle)
{
    __wt_free(session, handle->stat_array);
}

static void
__stat_dsrc_clear_counters(WT_DSRC_STATS *stats)
{
    stats->cache_bytes_read = 0;
    stats->cache_bytes_write = 0;
    stats->cache_read = 0;
    stats->cache_pages_requested = 0;
    stats->layered_curs_blind_remove_follower = 0;
    stats->layered_curs_blind_remove_ingest_deleted = 0;
}

static void
__stat_dsrc_clear_gauges(WT_DSRC_STATS *stats)
{
    WT_UNUSED(stats);

    /* not clearing cache_bytes_inuse */
    /* not clearing cache_bytes_dirty */
}

static void
__stat_dsrc_clear_none(WT_DSRC_STATS *stats)
{
    stats->autocommit_readonly_retry = 0;
    stats->autocommit_update_retry = 0;
    stats->backup_blocks_compressed = 0;
    stats->backup_blocks_uncompressed = 0;
    stats->disagg_block_hs_byte_read = 0;
    stats->disagg_block_hs_byte_write = 0;
    stats->disagg_block_get = 0;
    stats->disagg_block_get_cold = 0;
    stats->disagg_block_hs_get = 0;
    stats->disagg_block_plh_put_failed = 0;
    stats->disagg_block_page_discard = 0;
    stats->disagg_block_put = 0;
    stats->disagg_block_put_cold = 0;
    stats->disagg_block_hs_put = 0;
    stats->disagg_block_read_ahead_frontier = 0;
    stats->block_extension = 0;
    stats->block_alloc = 0;
    stats->block_free = 0;
    stats->block_checkpoint_size = 0;
    stats->allocation_size = 0;
    stats->block_reuse_bytes = 0;
    stats->block_magic = 0;
    stats->block_major = 0;
    stats->block_size = 0;
    stats->block_minor = 0;
    stats->btree_size_deleted_key_bytes = 0;
    stats->btree_size_deleted_key_count = 0;
    stats->btree_size_deleted_value_bytes = 0;
    stats->btree_size_deleted_value_count = 0;
    stats->btree_size_internal_bytes = 0;
    stats->btree_size_internal_pages = 0;
    stats->btree_size_key_bytes = 0;
    stats->btree_size_key_count = 0;
    stats->btree_size_leaf_bytes = 0;
    stats->btree_size_leaf_hist_0 = 0;
    stats->btree_size_leaf_hist_1 = 0;
    stats->btree_size_leaf_hist_2 = 0;
    stats->btree_size_leaf_hist_3 = 0;
    stats->btree_size_leaf_hist_4 = 0;
    stats->btree_size_leaf_hist_5 = 0;
    stats->btree_size_leaf_hist_6 = 0;
    stats->btree_size_leaf_hist_7 = 0;
    stats->btree_size_leaf_hist_8 = 0;
    stats->btree_size_leaf_hist_buckets = 0;
    stats->btree_size_leaf_hist_ceiling = 0;
    stats->btree_size_leaf_pages = 0;
    stats->btree_size_overflow_bytes = 0;
    stats->btree_size_overflow_pages = 0;
    stats->btree_size_no_image_pages = 0;
    stats->btree_size_value_bytes = 0;
    stats->btree_size_value_count = 0;
    /* not clearing btree_checkpoint_generation */
    /* not clearing btree_clean_checkpoint_timer */
    /* not clearing btree_compact_pages_selected_inmem */
    /* not clearing btree_compact_pages_reviewed */
    /* not clearing btree_compact_pages_rewritten */
    /* not clearing btree_compact_pages_skipped */
    /* not clearing btree_compact_bytes_rewritten_expected */
    /* not clearing btree_compact_pages_rewritten_expected */
    /* not clearing btree_checkpoint_pages_reconciled */
    /* not clearing btree_compact_skipped */
    stats->btree_column_internal = 0;
    stats->btree_column_rle = 0;
    stats->btree_column_deleted = 0;
    stats->btree_column_variable = 0;
    stats->btree_fixed_len = 0;
    stats->btree_maxintlpage = 0;
    stats->btree_maxleafkey = 0;
    stats->btree_maxleafpage = 0;
    stats->btree_maxleafvalue = 0;
    stats->btree_maximum_depth = 0;
    stats->btree_entries = 0;
    stats->btree_obsolete_ondisk_kv_bytes = 0;
    stats->btree_obsolete_ondisk_kv_bytes_mixed = 0;
    stats->btree_overflow = 0;
    stats->btree_obsolete_ondisk_kv_analyzed = 0;
    stats->btree_obsolete_ondisk_kv_pages = 0;
    stats->btree_row_empty_values = 0;
    stats->btree_row_internal = 0;
    stats->btree_row_leaf_avg_entries = 0;
    stats->btree_row_leaf = 0;
    stats->btree_row_leaf_pages = 0;
    /* not clearing btree_checkpoint_reconcile_duration */
    stats->cache_eviction_app_threads_fill_ratio_lt_25 = 0;
    stats->cache_eviction_app_threads_fill_ratio_25_50 = 0;
    stats->cache_eviction_app_threads_fill_ratio_50_75 = 0;
    stats->cache_eviction_app_threads_fill_ratio_gt_75 = 0;
    stats->cache_eviction_app_threads_skip_updates_dirty_page = 0;
    /* not clearing cache_bytes_dirty_total */
    stats->cache_read_trimmed_bytes = 0;
    stats->cache_eviction_blocked_checkpoint = 0;
    stats->cache_eviction_blocked_checkpoint_hs = 0;
    stats->cache_write_restore_scrub_skipped_dirty = 0;
    stats->eviction_fail = 0;
    stats->cache_eviction_blocked_disagg_dirty_internal_page = 0;
    stats->cache_eviction_blocked_no_ts_checkpoint_race_1 = 0;
    stats->cache_eviction_blocked_no_ts_checkpoint_race_2 = 0;
    stats->cache_eviction_blocked_no_ts_checkpoint_race_3 = 0;
    stats->cache_eviction_blocked_no_ts_checkpoint_race_4 = 0;
    stats->cache_eviction_blocked_remove_hs_race_with_checkpoint = 0;
    stats->cache_eviction_blocked_no_progress = 0;
    stats->cache_eviction_blocked_prefetched = 0;
    stats->cache_eviction_pages_queued_updates = 0;
    stats->cache_eviction_pages_queued_clean = 0;
    stats->cache_eviction_pages_queued_dirty = 0;
    stats->cache_eviction_pages_seen_updates = 0;
    stats->cache_eviction_pages_seen_clean = 0;
    stats->cache_eviction_pages_seen_dirty = 0;
    stats->eviction_walk_passes = 0;
    stats->cache_eviction_target_page_lt10 = 0;
    stats->cache_eviction_target_page_lt32 = 0;
    stats->cache_eviction_target_page_ge128 = 0;
    stats->cache_eviction_target_page_lt64 = 0;
    stats->cache_eviction_target_page_lt128 = 0;
    stats->cache_eviction_target_page_reduced = 0;
    stats->cache_eviction_blocked_prune_timestamp = 0;
    stats->cache_eviction_blocked_hazard = 0;
    stats->cache_eviction_hs_cursor_not_cached = 0;
    stats->cache_hs_insert = 0;
    stats->cache_hs_insert_restart = 0;
    stats->cache_hs_key_processed = 0;
    stats->cache_hs_read = 0;
    stats->cache_hs_read_miss = 0;
    stats->cache_hs_read_squash = 0;
    stats->cache_hs_order_lose_durable_timestamp = 0;
    stats->cache_hs_key_truncate_rts_unstable = 0;
    stats->cache_hs_key_truncate_rts = 0;
    stats->cache_hs_btree_truncate = 0;
    stats->cache_hs_key_truncate = 0;
    stats->cache_hs_order_remove = 0;
    stats->cache_hs_key_truncate_onpage_removal = 0;
    stats->cache_hs_btree_truncate_dryrun = 0;
    stats->cache_hs_key_truncate_rts_unstable_dryrun = 0;
    stats->cache_hs_key_truncate_rts_dryrun = 0;
    stats->cache_hs_update_processed = 0;
    stats->cache_hs_order_reinsert = 0;
    stats->cache_hs_write_squash = 0;
    stats->cache_inmem_splittable = 0;
    stats->cache_inmem_split = 0;
    stats->cache_inmem_split_ingest = 0;
    stats->cache_eviction_blocked_internal_page_split = 0;
    stats->cache_eviction_internal = 0;
    stats->cache_read_internal = 0;
    stats->cache_eviction_split_internal = 0;
    stats->cache_read_leaf = 0;
    stats->cache_eviction_split_leaf = 0;
    stats->cache_eviction_random_sample_inmem_root = 0;
    stats->cache_eviction_dirty = 0;
    stats->cache_eviction_blocked_multi_block_reconciliation_during_checkpoint = 0;
    stats->cache_read_internal_delta = 0;
    stats->cache_read_leaf_delta = 0;
    stats->cache_eviction_trigger_dirty_reached = 0;
    stats->cache_eviction_trigger_reached = 0;
    stats->cache_eviction_trigger_updates_reached = 0;
    stats->cache_cas_btree_max_lsn_race = 0;
    stats->cache_obsolete_updates_removed = 0;
    stats->cache_eviction_blocked_overflow_keys = 0;
    stats->cache_read_overflow = 0;
    stats->cache_eviction_blocked_materialization = 0;
    stats->cache_eviction_blocked_disagg_next_checkpoint = 0;
    stats->cache_eviction_deepen = 0;
    stats->cache_write_hs = 0;
    stats->cache_eviction_dirty_obsolete_tw = 0;
    stats->cache_eviction_ahead_of_last_materialized_lsn = 0;
    stats->cache_read_deleted = 0;
    stats->cache_read_deleted_prepared = 0;
    stats->cache_read_checkpoint = 0;
    stats->cache_read_trimmed = 0;
    stats->cache_pages_prefetch = 0;
    stats->cache_pages_requested_internal = 0;
    stats->cache_pages_requested_leaf = 0;
    stats->cache_pages_requested_hs = 0;
    stats->cache_eviction_pages_seen = 0;
    stats->cache_eviction_multiblock_checkpoint_flagged = 0;
    stats->cache_eviction_multiblock_split_re_reconciled = 0;
    stats->cache_write = 0;
    stats->cache_write_restore_scrub_checkpoint = 0;
    stats->cache_write_restore_invisible = 0;
    stats->cache_write_restore_scrub = 0;
    stats->cache_eviction_blocked_precise_checkpoint = 0;
    stats->cache_evict_split_failed_lock = 0;
    stats->cache_eviction_blocked_recently_modified = 0;
    stats->cache_scrub_restore = 0;
    stats->cache_reverse_splits = 0;
    stats->cache_reverse_splits_skipped_vlcs = 0;
    stats->cache_eviction_hs_shared_cursor_not_cached = 0;
    stats->cache_read_delta_updates = 0;
    stats->cache_read_restored_tombstone_bytes = 0;
    stats->cache_hs_insert_full_update = 0;
    stats->cache_hs_insert_reverse_modify = 0;
    /* not clearing cache_bytes_dirty_internal */
    /* not clearing cache_bytes_dirty_leaf */
    stats->cache_eviction_blocked_uncommitted_truncate = 0;
    stats->cache_eviction_clean = 0;
    /* not clearing cache_state_gen_avg_gap */
    /* not clearing cache_state_avg_written_size */
    /* not clearing cache_state_avg_visited_age */
    /* not clearing cache_state_avg_unvisited_age */
    /* not clearing cache_state_pages_clean */
    /* not clearing cache_state_gen_current */
    /* not clearing cache_state_pages_dirty */
    /* not clearing cache_state_root_entries */
    /* not clearing cache_state_pages_internal */
    /* not clearing cache_state_pages_leaf */
    /* not clearing cache_state_gen_max_gap */
    /* not clearing cache_state_max_pagesize */
    /* not clearing cache_state_min_written_size */
    /* not clearing cache_state_unvisited_count */
    /* not clearing cache_state_smaller_alloc_size */
    /* not clearing cache_state_memory */
    /* not clearing cache_state_queued */
    /* not clearing cache_state_not_queueable */
    /* not clearing cache_state_refs_skipped */
    /* not clearing cache_state_root_size */
    /* not clearing cache_state_pages */
    stats->checkpoint_cleanup_pages_deleted_not_visible_all = 0;
    stats->checkpoint_cleanup_pages_evict = 0;
    stats->checkpoint_cleanup_pages_obsolete_tw = 0;
    stats->checkpoint_cleanup_pages_read_reclaim_space = 0;
    stats->checkpoint_cleanup_pages_read_obsolete_tw = 0;
    stats->checkpoint_cleanup_pages_removed = 0;
    stats->checkpoint_cleanup_pages_walk_skipped = 0;
    stats->checkpoint_cleanup_pages_visited = 0;
    stats->checkpoint_snapshot_acquired = 0;
    /* not clearing compress_precomp_intl_max_page_size */
    /* not clearing compress_precomp_leaf_max_page_size */
    stats->compress_write_fail = 0;
    stats->compress_write_too_small = 0;
    stats->compress_read = 0;
    stats->compress_read_ratio_hist_max = 0;
    stats->compress_read_ratio_hist_2 = 0;
    stats->compress_read_ratio_hist_4 = 0;
    stats->compress_read_ratio_hist_8 = 0;
    stats->compress_read_ratio_hist_16 = 0;
    stats->compress_read_ratio_hist_32 = 0;
    stats->compress_read_ratio_hist_64 = 0;
    stats->compress_write = 0;
    stats->compress_write_ratio_hist_max = 0;
    stats->compress_write_ratio_hist_2 = 0;
    stats->compress_write_ratio_hist_4 = 0;
    stats->compress_write_ratio_hist_8 = 0;
    stats->compress_write_ratio_hist_16 = 0;
    stats->compress_write_ratio_hist_32 = 0;
    stats->compress_write_ratio_hist_64 = 0;
    stats->cursor_tree_walk_del_leaf_page_skip = 0;
    stats->cursor_next_skip_total = 0;
    stats->cursor_prev_skip_total = 0;
    stats->cursor_skip_hs_cur_position = 0;
    stats->cursor_tree_walk_read_only_del_internal_page_skip = 0;
    stats->cursor_tree_walk_inmem_del_page_skip = 0;
    stats->cursor_tree_walk_ondisk_del_internal_page_skip = 0;
    stats->cursor_tree_walk_ondisk_del_page_skip = 0;
    stats->cursor_search_near_prefix_fast_paths = 0;
    stats->cursor_tree_walk_skip_lock_contended = 0;
    stats->cursor_reposition_failed = 0;
    stats->cursor_reposition = 0;
    stats->cursor_insert_bulk = 0;
    stats->cursor_reopen = 0;
    stats->cursor_cache = 0;
    stats->cursor_create = 0;
    stats->cursor_bound_error = 0;
    stats->cursor_bounds_reset = 0;
    stats->cursor_bounds_comparisons = 0;
    stats->cursor_bounds_next_unpositioned = 0;
    stats->cursor_bounds_next_early_exit = 0;
    stats->cursor_bounds_prev_unpositioned = 0;
    stats->cursor_bounds_prev_early_exit = 0;
    stats->cursor_bounds_search_early_exit = 0;
    stats->cursor_bounds_search_near_repositioned_cursor = 0;
    stats->cursor_cache_error = 0;
    stats->cursor_close_error = 0;
    stats->cursor_compare_error = 0;
    stats->cursor_equals_error = 0;
    stats->cursor_get_key_error = 0;
    stats->cursor_get_value_error = 0;
    stats->cursor_insert_error = 0;
    stats->cursor_largest_key_error = 0;
    stats->cursor_modify_error = 0;
    stats->cursor_next_error = 0;
    stats->cursor_next_hs_tombstone = 0;
    stats->cursor_next_skip_lt_100 = 0;
    stats->cursor_next_skip_ge_100 = 0;
    stats->cursor_next_random_error = 0;
    stats->cursor_next_raw_kv_batch = 0;
    stats->cursor_next_raw_kv_batch_error = 0;
    stats->cursor_prev_error = 0;
    stats->cursor_prev_hs_tombstone = 0;
    stats->cursor_prev_skip_ge_100 = 0;
    stats->cursor_prev_skip_lt_100 = 0;
    stats->cursor_reconfigure_error = 0;
    stats->cursor_remove_error = 0;
    stats->cursor_reopen_error = 0;
    stats->cursor_reserve_error = 0;
    stats->cursor_reset_error = 0;
    stats->cursor_search_error = 0;
    stats->cursor_search_near_error = 0;
    stats->cursor_update_error = 0;
    stats->cursor_insert = 0;
    stats->cursor_insert_bytes = 0;
    stats->cursor_modify = 0;
    stats->cursor_modify_bytes = 0;
    stats->cursor_modify_bytes_touch = 0;
    stats->cursor_next = 0;
    stats->cursor_next_raw_kv_batch_allocations = 0;
    stats->cursor_next_raw_kv_batch_requested = 0;
    stats->cursor_next_raw_kv_batch_result = 0;
    /* not clearing cursor_open_count */
    /* not clearing cursor_open_time_user_usecs */
    /* not clearing cursor_open_time_internal_usecs */
    stats->cursor_restart = 0;
    stats->cursor_prev = 0;
    stats->cursor_truncate_fast_delete_fallback_in_memory = 0;
    stats->cursor_truncate_fast_delete_fallback_pages = 0;
    stats->cursor_truncate_fast_delete_pages = 0;
    stats->cursor_truncate_fast_delete_pages_skipped_already_deleted = 0;
    stats->cursor_truncate_internal_bytes_dirtied = 0;
    stats->cursor_truncate_internal_pages_dirtied = 0;
    stats->cursor_remove = 0;
    stats->cursor_remove_bytes = 0;
    stats->cursor_reserve = 0;
    stats->cursor_reset = 0;
    stats->cursor_search = 0;
    stats->cursor_search_hs = 0;
    stats->cursor_search_near = 0;
    stats->cursor_truncate = 0;
    stats->cursor_update = 0;
    stats->cursor_update_bytes = 0;
    stats->cursor_update_bytes_changed = 0;
    stats->cursor_write_exceeds_disagg_page_limit = 0;
    stats->layered_curs_insert = 0;
    stats->layered_curs_modify = 0;
    stats->layered_curs_next = 0;
    stats->layered_curs_next_ingest = 0;
    stats->layered_curs_next_stable = 0;
    stats->layered_curs_open_stable = 0;
    stats->layered_curs_prev = 0;
    stats->layered_curs_prev_ingest = 0;
    stats->layered_curs_prev_stable = 0;
    stats->layered_curs_remove = 0;
    stats->layered_curs_reopen_stable = 0;
    stats->layered_curs_search_near = 0;
    stats->layered_curs_search_near_ingest = 0;
    stats->layered_curs_search_near_stable = 0;
    stats->layered_curs_search = 0;
    stats->layered_curs_search_ingest = 0;
    stats->layered_curs_search_stable = 0;
    stats->layered_curs_open_stable_ckpt_pickup_race = 0;
    stats->layered_curs_open_stable_refused = 0;
    stats->layered_curs_open_stable_stepdown_race = 0;
    stats->layered_curs_update = 0;
    stats->layered_curs_restore_walk = 0;
    stats->layered_stable_live_open_refused = 0;
    stats->layered_curs_stable_value_tombstone_prefix = 0;
    stats->layered_curs_stable_value_tombstone_suffix = 0;
    stats->layered_curs_stable_value_tombstone = 0;
    stats->layered_curs_stable_value_tombstone_x3 = 0;
    stats->layered_table_manager_checkpoints = 0;
    stats->layered_table_manager_checkpoints_disagg_pick_up_failed = 0;
    stats->layered_table_manager_checkpoints_disagg_pick_up_succeed = 0;
    stats->layered_truncate_ingest_tombstones_written = 0;
    stats->layered_table_manager_logops_applied = 0;
    stats->layered_table_manager_logops_skipped = 0;
    stats->layered_table_manager_skip_lsn = 0;
    stats->layered_truncate_list_search_calls = 0;
    stats->layered_truncate_list_gc_runs = 0;
    stats->layered_truncate_list_gc_entries_removed = 0;
    stats->layered_truncate_list_search_entries_walked = 0;
    stats->layered_truncate_list_gc_entries_examined = 0;
    stats->layered_truncate_list_entries_inserted = 0;
    stats->layered_truncate_list_clear_entries_removed = 0;
    stats->layered_truncate_list_rollback_entries_removed = 0;
    stats->layered_truncate_list_search_hits = 0;
    stats->layered_truncate_list_search_misses = 0;
    stats->layered_truncate_list_write_conflicts = 0;
    stats->rec_vlcs_emptied_pages = 0;
    stats->rec_time_window_bytes_ts = 0;
    stats->rec_time_window_bytes_txn = 0;
    stats->rec_average_internal_page_delta_chain_length = 0;
    stats->rec_average_leaf_page_delta_chain_length = 0;
    stats->rec_page_mods_le5 = 0;
    stats->rec_page_mods_le10 = 0;
    stats->rec_page_mods_le20 = 0;
    stats->rec_page_mods_le50 = 0;
    stats->rec_page_mods_le100 = 0;
    stats->rec_page_mods_le200 = 0;
    stats->rec_page_mods_le500 = 0;
    stats->rec_page_mods_gt500 = 0;
    stats->rec_hs_wrapup_next_prev_calls = 0;
    stats->rec_deleted_ref_discarded = 0;
    stats->rec_dictionary = 0;
    stats->rec_free_page_id_due_to_failed_replacement_reconciliation = 0;
    stats->rec_page_full_image_internal = 0;
    stats->rec_page_full_image_shared_hs_internal = 0;
    stats->rec_page_full_image_leaf = 0;
    stats->rec_page_full_image_shared_hs_leaf = 0;
    stats->rec_ingest_keep_prepare_rollback = 0;
    stats->rec_page_delta_internal_key_deleted = 0;
    stats->rec_page_delta_internal_key_updated = 0;
    stats->rec_page_delta_internal = 0;
    stats->rec_page_delta_shared_hs_internal = 0;
    stats->rec_suffix_compression = 0;
    stats->rec_multiblock_internal = 0;
    stats->rec_prefix_compression_delta = 0;
    stats->rec_prefix_compression_full = 0;
    stats->rec_page_delta_leaf = 0;
    stats->rec_page_delta_shared_hs_leaf = 0;
    stats->rec_multiblock_leaf = 0;
    stats->rec_overflow_key_leaf = 0;
    stats->rec_max_internal_page_deltas = 0;
    stats->rec_max_leaf_page_deltas = 0;
    stats->rec_multiblock_max = 0;
    stats->rec_ingest_garbage_collection_keys_disk_image = 0;
    stats->rec_ingest_garbage_collection_keys_update_chain = 0;
    stats->rec_overflow_value = 0;
    stats->rec_page_delta_rejected_chain_size = 0;
    stats->rec_page_delta_rejected_invalid_page_id = 0;
    stats->rec_page_delta_rejected_max_consecutive_exceeded = 0;
    stats->rec_page_delta_rejected_multiblock = 0;
    stats->rec_page_delta_rejected_non_single_page = 0;
    stats->rec_page_delta_rejected_size_threshold = 0;
    stats->rec_page_delta_rejected_delete_threshold = 0;
    stats->rec_page_delta_rejected_zero_entries = 0;
    stats->rec_page_delta_rejected_build_failed = 0;
    stats->rec_pages = 0;
    stats->rec_pages_eviction = 0;
    stats->rec_pages_size_1MB_to_10MB = 0;
    stats->rec_pages_size_10MB_to_100MB = 0;
    stats->rec_pages_size_100MB_to_1GB = 0;
    stats->rec_pages_size_1GB_plus = 0;
    stats->rec_page_delete = 0;
    stats->rec_page_delta_eligible = 0;
    stats->rec_time_aggr_newest_start_durable_ts = 0;
    stats->rec_time_aggr_newest_stop_durable_ts = 0;
    stats->rec_time_aggr_newest_stop_ts = 0;
    stats->rec_time_aggr_newest_stop_txn = 0;
    stats->rec_time_aggr_newest_txn = 0;
    stats->rec_time_aggr_oldest_start_ts = 0;
    stats->rec_time_aggr_prepared = 0;
    stats->rec_time_window_pages_prepared = 0;
    stats->rec_time_window_pages_durable_start_ts = 0;
    stats->rec_time_window_pages_start_ts = 0;
    stats->rec_time_window_pages_start_txn = 0;
    stats->rec_time_window_pages_durable_stop_ts = 0;
    stats->rec_time_window_pages_stop_ts = 0;
    stats->rec_time_window_pages_stop_txn = 0;
    stats->rec_pages_with_internal_deltas = 0;
    stats->rec_pages_with_leaf_deltas = 0;
    stats->rec_time_window_prepared = 0;
    stats->rec_time_window_durable_start_ts = 0;
    stats->rec_time_window_start_ts = 0;
    stats->rec_time_window_start_txn = 0;
    stats->rec_time_window_durable_stop_ts = 0;
    stats->rec_time_window_stop_ts = 0;
    stats->rec_time_window_stop_txn = 0;
    stats->rec_skip_write = 0;
    stats->session_compact = 0;
    stats->txn_read_race_prepare_commit = 0;
    stats->txn_read_overflow_remove = 0;
    stats->txn_read_race_prepare_update = 0;
    stats->txn_rts_btrees_applied = 0;
    stats->txn_rts_sweep_hs_keys_dryrun = 0;
    stats->txn_rts_hs_stop_older_than_newer_start = 0;
    stats->txn_rts_inconsistent_ckpt = 0;
    stats->txn_rts_keys_removed = 0;
    stats->txn_rts_keys_restored = 0;
    stats->txn_rts_keys_removed_dryrun = 0;
    stats->txn_rts_keys_restored_dryrun = 0;
    stats->txn_rts_prepared_fast_truncate_dryrun = 0;
    stats->txn_rts_hs_restore_tombstones = 0;
    stats->txn_rts_hs_restore_updates = 0;
    stats->txn_rts_prepared_fast_truncate = 0;
    stats->txn_rts_btrees_skipped = 0;
    stats->txn_rts_delete_rle_skipped = 0;
    stats->txn_rts_stable_rle_skipped = 0;
    stats->txn_rts_sweep_hs_keys = 0;
    stats->txn_rts_hs_restore_tombstones_dryrun = 0;
    stats->txn_rts_hs_restore_updates_dryrun = 0;
    stats->txn_rts_hs_removed = 0;
    stats->txn_rts_hs_removed_dryrun = 0;
    stats->txn_update_conflict = 0;
}

void
__wt_stat_dsrc_clear_single(WT_DSRC_STATS *stats, uint32_t otel_flag)
{
    switch (otel_flag) {
    case WT_STAT_OTEL_COUNTERS:
        __stat_dsrc_clear_counters(stats);
        return;
    case WT_STAT_OTEL_GAUGES:
        __stat_dsrc_clear_gauges(stats);
        return;
    case WT_STAT_OTEL_HISTOGRAMS:
        return;
    case WT_STAT_OTEL_NONE:
        __stat_dsrc_clear_none(stats);
        return;
    default:
        break;
    }

    __stat_dsrc_clear_counters(stats);
    __stat_dsrc_clear_gauges(stats);
    __stat_dsrc_clear_none(stats);
}

void
__wt_stat_dsrc_clear_all(WT_DSRC_STATS **stats, uint32_t otel_flag)
{
    u_int i;

    for (i = 0; i < WT_STAT_DSRC_COUNTER_SLOTS; ++i)
        __wt_stat_dsrc_clear_single(stats[i], otel_flag);
}

void
__wt_stat_dsrc_aggregate_single(WT_DSRC_STATS *from, WT_DSRC_STATS *to)
{
    to->autocommit_readonly_retry += from->autocommit_readonly_retry;
    to->autocommit_update_retry += from->autocommit_update_retry;
    to->backup_blocks_compressed += from->backup_blocks_compressed;
    to->backup_blocks_uncompressed += from->backup_blocks_uncompressed;
    to->disagg_block_hs_byte_read += from->disagg_block_hs_byte_read;
    to->disagg_block_hs_byte_write += from->disagg_block_hs_byte_write;
    to->disagg_block_get += from->disagg_block_get;
    to->disagg_block_get_cold += from->disagg_block_get_cold;
    to->disagg_block_hs_get += from->disagg_block_hs_get;
    to->disagg_block_plh_put_failed += from->disagg_block_plh_put_failed;
    to->disagg_block_page_discard += from->disagg_block_page_discard;
    to->disagg_block_put += from->disagg_block_put;
    to->disagg_block_put_cold += from->disagg_block_put_cold;
    to->disagg_block_hs_put += from->disagg_block_hs_put;
    to->disagg_block_read_ahead_frontier += from->disagg_block_read_ahead_frontier;
    to->block_extension += from->block_extension;
    to->block_alloc += from->block_alloc;
    to->block_free += from->block_free;
    to->block_checkpoint_size += from->block_checkpoint_size;
    if (from->allocation_size > to->allocation_size)
        to->allocation_size = from->allocation_size;
    to->block_reuse_bytes += from->block_reuse_bytes;
    if (from->block_magic > to->block_magic)
        to->block_magic = from->block_magic;
    if (from->block_major > to->block_major)
        to->block_major = from->block_major;
    to->block_size += from->block_size;
    if (from->block_minor > to->block_minor)
        to->block_minor = from->block_minor;
    to->btree_size_deleted_key_bytes += from->btree_size_deleted_key_bytes;
    to->btree_size_deleted_key_count += from->btree_size_deleted_key_count;
    to->btree_size_deleted_value_bytes += from->btree_size_deleted_value_bytes;
    to->btree_size_deleted_value_count += from->btree_size_deleted_value_count;
    to->btree_size_internal_bytes += from->btree_size_internal_bytes;
    to->btree_size_internal_pages += from->btree_size_internal_pages;
    to->btree_size_key_bytes += from->btree_size_key_bytes;
    to->btree_size_key_count += from->btree_size_key_count;
    to->btree_size_leaf_bytes += from->btree_size_leaf_bytes;
    to->btree_size_leaf_hist_0 += from->btree_size_leaf_hist_0;
    to->btree_size_leaf_hist_1 += from->btree_size_leaf_hist_1;
    to->btree_size_leaf_hist_2 += from->btree_size_leaf_hist_2;
    to->btree_size_leaf_hist_3 += from->btree_size_leaf_hist_3;
    to->btree_size_leaf_hist_4 += from->btree_size_leaf_hist_4;
    to->btree_size_leaf_hist_5 += from->btree_size_leaf_hist_5;
    to->btree_size_leaf_hist_6 += from->btree_size_leaf_hist_6;
    to->btree_size_leaf_hist_7 += from->btree_size_leaf_hist_7;
    to->btree_size_leaf_hist_8 += from->btree_size_leaf_hist_8;
    if (from->btree_size_leaf_hist_buckets > to->btree_size_leaf_hist_buckets)
        to->btree_size_leaf_hist_buckets = from->btree_size_leaf_hist_buckets;
    if (from->btree_size_leaf_hist_ceiling > to->btree_size_leaf_hist_ceiling)
        to->btree_size_leaf_hist_ceiling = from->btree_size_leaf_hist_ceiling;
    to->btree_size_leaf_pages += from->btree_size_leaf_pages;
    to->btree_size_overflow_bytes += from->btree_size_overflow_bytes;
    to->btree_size_overflow_pages += from->btree_size_overflow_pages;
    to->btree_size_no_image_pages += from->btree_size_no_image_pages;
    to->btree_size_value_bytes += from->btree_size_value_bytes;
    to->btree_size_value_count += from->btree_size_value_count;
    to->btree_checkpoint_generation += from->btree_checkpoint_generation;
    to->btree_clean_checkpoint_timer += from->btree_clean_checkpoint_timer;
    to->btree_compact_pages_selected_inmem += from->btree_compact_pages_selected_inmem;
    to->btree_compact_pages_reviewed += from->btree_compact_pages_reviewed;
    to->btree_compact_pages_rewritten += from->btree_compact_pages_rewritten;
    to->btree_compact_pages_skipped += from->btree_compact_pages_skipped;
    to->btree_compact_bytes_rewritten_expected += from->btree_compact_bytes_rewritten_expected;
    to->btree_compact_pages_rewritten_expected += from->btree_compact_pages_rewritten_expected;
    to->btree_checkpoint_pages_reconciled += from->btree_checkpoint_pages_reconciled;
    to->btree_compact_skipped += from->btree_compact_skipped;
    to->btree_column_internal += from->btree_column_internal;
    to->btree_column_rle += from->btree_column_rle;
    to->btree_column_deleted += from->btree_column_deleted;
    to->btree_column_variable += from->btree_column_variable;
    if (from->btree_fixed_len > to->btree_fixed_len)
        to->btree_fixed_len = from->btree_fixed_len;
    if (from->btree_maxintlpage > to->btree_maxintlpage)
        to->btree_maxintlpage = from->btree_maxintlpage;
    if (from->btree_maxleafkey > to->btree_maxleafkey)
        to->btree_maxleafkey = from->btree_maxleafkey;
    if (from->btree_maxleafpage > to->btree_maxleafpage)
        to->btree_maxleafpage = from->btree_maxleafpage;
    if (from->btree_maxleafvalue > to->btree_maxleafvalue)
        to->btree_maxleafvalue = from->btree_maxleafvalue;
    if (from->btree_maximum_depth > to->btree_maximum_depth)
        to->btree_maximum_depth = from->btree_maximum_depth;
    to->btree_entries += from->btree_entries;
    to->btree_obsolete_ondisk_kv_bytes += from->btree_obsolete_ondisk_kv_bytes;
    to->btree_obsolete_ondisk_kv_bytes_mixed += from->btree_obsolete_ondisk_kv_bytes_mixed;
    to->btree_overflow += from->btree_overflow;
    to->btree_obsolete_ondisk_kv_analyzed += from->btree_obsolete_ondisk_kv_analyzed;
    to->btree_obsolete_ondisk_kv_pages += from->btree_obsolete_ondisk_kv_pages;
    to->btree_row_empty_values += from->btree_row_empty_values;
    to->btree_row_internal += from->btree_row_internal;
    to->btree_row_leaf_avg_entries += from->btree_row_leaf_avg_entries;
    to->btree_row_leaf += from->btree_row_leaf;
    to->btree_row_leaf_pages += from->btree_row_leaf_pages;
    to->btree_checkpoint_reconcile_duration += from->btree_checkpoint_reconcile_duration;
    to->cache_eviction_app_threads_fill_ratio_lt_25 +=
      from->cache_eviction_app_threads_fill_ratio_lt_25;
    to->cache_eviction_app_threads_fill_ratio_25_50 +=
      from->cache_eviction_app_threads_fill_ratio_25_50;
    to->cache_eviction_app_threads_fill_ratio_50_75 +=
      from->cache_eviction_app_threads_fill_ratio_50_75;
    to->cache_eviction_app_threads_fill_ratio_gt_75 +=
      from->cache_eviction_app_threads_fill_ratio_gt_75;
    to->cache_eviction_app_threads_skip_updates_dirty_page +=
      from->cache_eviction_app_threads_skip_updates_dirty_page;
    to->cache_bytes_inuse += from->cache_bytes_inuse;
    to->cache_bytes_dirty_total += from->cache_bytes_dirty_total;
    to->cache_bytes_read += from->cache_bytes_read;
    to->cache_read_trimmed_bytes += from->cache_read_trimmed_bytes;
    to->cache_bytes_write += from->cache_bytes_write;
    to->cache_eviction_blocked_checkpoint += from->cache_eviction_blocked_checkpoint;
    to->cache_eviction_blocked_checkpoint_hs += from->cache_eviction_blocked_checkpoint_hs;
    to->cache_write_restore_scrub_skipped_dirty += from->cache_write_restore_scrub_skipped_dirty;
    to->eviction_fail += from->eviction_fail;
    to->cache_eviction_blocked_disagg_dirty_internal_page +=
      from->cache_eviction_blocked_disagg_dirty_internal_page;
    to->cache_eviction_blocked_no_ts_checkpoint_race_1 +=
      from->cache_eviction_blocked_no_ts_checkpoint_race_1;
    to->cache_eviction_blocked_no_ts_checkpoint_race_2 +=
      from->cache_eviction_blocked_no_ts_checkpoint_race_2;
    to->cache_eviction_blocked_no_ts_checkpoint_race_3 +=
      from->cache_eviction_blocked_no_ts_checkpoint_race_3;
    to->cache_eviction_blocked_no_ts_checkpoint_race_4 +=
      from->cache_eviction_blocked_no_ts_checkpoint_race_4;
    to->cache_eviction_blocked_remove_hs_race_with_checkpoint +=
      from->cache_eviction_blocked_remove_hs_race_with_checkpoint;
    to->cache_eviction_blocked_no_progress += from->cache_eviction_blocked_no_progress;
    to->cache_eviction_blocked_prefetched += from->cache_eviction_blocked_prefetched;
    to->cache_eviction_pages_queued_updates += from->cache_eviction_pages_queued_updates;
    to->cache_eviction_pages_queued_clean += from->cache_eviction_pages_queued_clean;
    to->cache_eviction_pages_queued_dirty += from->cache_eviction_pages_queued_dirty;
    to->cache_eviction_pages_seen_updates += from->cache_eviction_pages_seen_updates;
    to->cache_eviction_pages_seen_clean += from->cache_eviction_pages_seen_clean;
    to->cache_eviction_pages_seen_dirty += from->cache_eviction_pages_seen_dirty;
    to->eviction_walk_passes += from->eviction_walk_passes;
    to->cache_eviction_target_page_lt10 += from->cache_eviction_target_page_lt10;
    to->cache_eviction_target_page_lt32 += from->cache_eviction_target_page_lt32;
    to->cache_eviction_target_page_ge128 += from->cache_eviction_target_page_ge128;
    to->cache_eviction_target_page_lt64 += from->cache_eviction_target_page_lt64;
    to->cache_eviction_target_page_lt128 += from->cache_eviction_target_page_lt128;
    to->cache_eviction_target_page_reduced += from->cache_eviction_target_page_reduced;
    to->cache_eviction_blocked_prune_timestamp += from->cache_eviction_blocked_prune_timestamp;
    to->cache_eviction_blocked_hazard += from->cache_eviction_blocked_hazard;
    to->cache_eviction_hs_cursor_not_cached += from->cache_eviction_hs_cursor_not_cached;
    to->cache_hs_insert += from->cache_hs_insert;
    to->cache_hs_insert_restart += from->cache_hs_insert_restart;
    to->cache_hs_key_processed += from->cache_hs_key_processed;
    to->cache_hs_read += from->cache_hs_read;
    to->cache_hs_read_miss += from->cache_hs_read_miss;
    to->cache_hs_read_squash += from->cache_hs_read_squash;
    to->cache_hs_order_lose_durable_timestamp += from->cache_hs_order_lose_durable_timestamp;
    to->cache_hs_key_truncate_rts_unstable += from->cache_hs_key_truncate_rts_unstable;
    to->cache_hs_key_truncate_rts += from->cache_hs_key_truncate_rts;
    to->cache_hs_btree_truncate += from->cache_hs_btree_truncate;
    to->cache_hs_key_truncate += from->cache_hs_key_truncate;
    to->cache_hs_order_remove += from->cache_hs_order_remove;
    to->cache_hs_key_truncate_onpage_removal += from->cache_hs_key_truncate_onpage_removal;
    to->cache_hs_btree_truncate_dryrun += from->cache_hs_btree_truncate_dryrun;
    to->cache_hs_key_truncate_rts_unstable_dryrun +=
      from->cache_hs_key_truncate_rts_unstable_dryrun;
    to->cache_hs_key_truncate_rts_dryrun += from->cache_hs_key_truncate_rts_dryrun;
    to->cache_hs_update_processed += from->cache_hs_update_processed;
    to->cache_hs_order_reinsert += from->cache_hs_order_reinsert;
    to->cache_hs_write_squash += from->cache_hs_write_squash;
    to->cache_inmem_splittable += from->cache_inmem_splittable;
    to->cache_inmem_split += from->cache_inmem_split;
    to->cache_inmem_split_ingest += from->cache_inmem_split_ingest;
    to->cache_eviction_blocked_internal_page_split +=
      from->cache_eviction_blocked_internal_page_split;
    to->cache_eviction_internal += from->cache_eviction_internal;
    to->cache_read_internal += from->cache_read_internal;
    to->cache_eviction_split_internal += from->cache_eviction_split_internal;
    to->cache_read_leaf += from->cache_read_leaf;
    to->cache_eviction_split_leaf += from->cache_eviction_split_leaf;
    to->cache_eviction_random_sample_inmem_root += from->cache_eviction_random_sample_inmem_root;
    to->cache_eviction_dirty += from->cache_eviction_dirty;
    to->cache_eviction_blocked_multi_block_reconciliation_during_checkpoint +=
      from->cache_eviction_blocked_multi_block_reconciliation_during_checkpoint;
    to->cache_read_internal_delta += from->cache_read_internal_delta;
    to->cache_read_leaf_delta += from->cache_read_leaf_delta;
    to->cache_eviction_trigger_dirty_reached += from->cache_eviction_trigger_dirty_reached;
    to->cache_eviction_trigger_reached += from->cache_eviction_trigger_reached;
    to->cache_eviction_trigger_updates_reached += from->cache_eviction_trigger_updates_reached;
    to->cache_cas_btree_max_lsn_race += from->cache_cas_btree_max_lsn_race;
    to->cache_obsolete_updates_removed += from->cache_obsolete_updates_removed;
    to->cache_eviction_blocked_overflow_keys += from->cache_eviction_blocked_overflow_keys;
    to->cache_read_overflow += from->cache_read_overflow;
    to->cache_eviction_blocked_materialization += from->cache_eviction_blocked_materialization;
    to->cache_eviction_blocked_disagg_next_checkpoint +=
      from->cache_eviction_blocked_disagg_next_checkpoint;
    to->cache_eviction_deepen += from->cache_eviction_deepen;
    to->cache_write_hs += from->cache_write_hs;
    to->cache_eviction_dirty_obsolete_tw += from->cache_eviction_dirty_obsolete_tw;
    to->cache_eviction_ahead_of_last_materialized_lsn +=
      from->cache_eviction_ahead_of_last_materialized_lsn;
    to->cache_read += from->cache_read;
    to->cache_read_deleted += from->cache_read_deleted;
    to->cache_read_deleted_prepared += from->cache_read_deleted_prepared;
    to->cache_read_checkpoint += from->cache_read_checkpoint;
    to->cache_read_trimmed += from->cache_read_trimmed;
    to->cache_pages_requested += from->cache_pages_requested;
    to->cache_pages_prefetch += from->cache_pages_prefetch;
    to->cache_pages_requested_internal += from->cache_pages_requested_internal;
    to->cache_pages_requested_leaf += from->cache_pages_requested_leaf;
    to->cache_pages_requested_hs += from->cache_pages_requested_hs;
    to->cache_eviction_pages_seen += from->cache_eviction_pages_seen;
    to->cache_eviction_multiblock_checkpoint_flagged +=
      from->cache_eviction_multiblock_checkpoint_flagged;
    to->cache_eviction_multiblock_split_re_reconciled +=
      from->cache_eviction_multiblock_split_re_reconciled;
    to->cache_write += from->cache_write;
    to->cache_write_restore_scrub_checkpoint += from->cache_write_restore_scrub_checkpoint;
    to->cache_write_restore_invisible += from->cache_write_restore_invisible;
    to->cache_write_restore_scrub += from->cache_write_restore_scrub;
    to->cache_eviction_blocked_precise_checkpoint +=
      from->cache_eviction_blocked_precise_checkpoint;
    to->cache_evict_split_failed_lock += from->cache_evict_split_failed_lock;
    to->cache_eviction_blocked_recently_modified += from->cache_eviction_blocked_recently_modified;
    to->cache_scrub_restore += from->cache_scrub_restore;
    to->cache_reverse_splits += from->cache_reverse_splits;
    to->cache_reverse_splits_skipped_vlcs += from->cache_reverse_splits_skipped_vlcs;
    to->cache_eviction_hs_shared_cursor_not_cached +=
      from->cache_eviction_hs_shared_cursor_not_cached;
    to->cache_read_delta_updates += from->cache_read_delta_updates;
    to->cache_read_restored_tombstone_bytes += from->cache_read_restored_tombstone_bytes;
    to->cache_hs_insert_full_update += from->cache_hs_insert_full_update;
    to->cache_hs_insert_reverse_modify += from->cache_hs_insert_reverse_modify;
    to->cache_bytes_dirty += from->cache_bytes_dirty;
    to->cache_bytes_dirty_internal += from->cache_bytes_dirty_internal;
    to->cache_bytes_dirty_leaf += from->cache_bytes_dirty_leaf;
    to->cache_eviction_blocked_uncommitted_truncate +=
      from->cache_eviction_blocked_uncommitted_truncate;
    to->cache_eviction_clean += from->cache_eviction_clean;
    to->cache_state_gen_avg_gap += from->cache_state_gen_avg_gap;
    to->cache_state_avg_written_size += from->cache_state_avg_written_size;
    to->cache_state_avg_visited_age += from->cache_state_avg_visited_age;
    to->cache_state_avg_unvisited_age += from->cache_state_avg_unvisited_age;
    to->cache_state_pages_clean += from->cache_state_pages_clean;
    to->cache_state_gen_current += from->cache_state_gen_current;
    to->cache_state_pages_dirty += from->cache_state_pages_dirty;
    to->cache_state_root_entries += from->cache_state_root_entries;
    to->cache_state_pages_internal += from->cache_state_pages_internal;
    to->cache_state_pages_leaf += from->cache_state_pages_leaf;
    to->cache_state_gen_max_gap += from->cache_state_gen_max_gap;
    to->cache_state_max_pagesize += from->cache_state_max_pagesize;
    to->cache_state_min_written_size += from->cache_state_min_written_size;
    to->cache_state_unvisited_count += from->cache_state_unvisited_count;
    to->cache_state_smaller_alloc_size += from->cache_state_smaller_alloc_size;
    to->cache_state_memory += from->cache_state_memory;
    to->cache_state_queued += from->cache_state_queued;
    to->cache_state_not_queueable += from->cache_state_not_queueable;
    to->cache_state_refs_skipped += from->cache_state_refs_skipped;
    to->cache_state_root_size += from->cache_state_root_size;
    to->cache_state_pages += from->cache_state_pages;
    to->checkpoint_cleanup_pages_deleted_not_visible_all +=
      from->checkpoint_cleanup_pages_deleted_not_visible_all;
    to->checkpoint_cleanup_pages_evict += from->checkpoint_cleanup_pages_evict;
    to->checkpoint_cleanup_pages_obsolete_tw += from->checkpoint_cleanup_pages_obsolete_tw;
    to->checkpoint_cleanup_pages_read_reclaim_space +=
      from->checkpoint_cleanup_pages_read_reclaim_space;
    to->checkpoint_cleanup_pages_read_obsolete_tw +=
      from->checkpoint_cleanup_pages_read_obsolete_tw;
    to->checkpoint_cleanup_pages_removed += from->checkpoint_cleanup_pages_removed;
    to->checkpoint_cleanup_pages_walk_skipped += from->checkpoint_cleanup_pages_walk_skipped;
    to->checkpoint_cleanup_pages_visited += from->checkpoint_cleanup_pages_visited;
    to->checkpoint_snapshot_acquired += from->checkpoint_snapshot_acquired;
    to->compress_precomp_intl_max_page_size += from->compress_precomp_intl_max_page_size;
    to->compress_precomp_leaf_max_page_size += from->compress_precomp_leaf_max_page_size;
    to->compress_write_fail += from->compress_write_fail;
    to->compress_write_too_small += from->compress_write_too_small;
    to->compress_read += from->compress_read;
    to->compress_read_ratio_hist_max += from->compress_read_ratio_hist_max;
    to->compress_read_ratio_hist_2 += from->compress_read_ratio_hist_2;
    to->compress_read_ratio_hist_4 += from->compress_read_ratio_hist_4;
    to->compress_read_ratio_hist_8 += from->compress_read_ratio_hist_8;
    to->compress_read_ratio_hist_16 += from->compress_read_ratio_hist_16;
    to->compress_read_ratio_hist_32 += from->compress_read_ratio_hist_32;
    to->compress_read_ratio_hist_64 += from->compress_read_ratio_hist_64;
    to->compress_write += from->compress_write;
    to->compress_write_ratio_hist_max += from->compress_write_ratio_hist_max;
    to->compress_write_ratio_hist_2 += from->compress_write_ratio_hist_2;
    to->compress_write_ratio_hist_4 += from->compress_write_ratio_hist_4;
    to->compress_write_ratio_hist_8 += from->compress_write_ratio_hist_8;
    to->compress_write_ratio_hist_16 += from->compress_write_ratio_hist_16;
    to->compress_write_ratio_hist_32 += from->compress_write_ratio_hist_32;
    to->compress_write_ratio_hist_64 += from->compress_write_ratio_hist_64;
    to->cursor_tree_walk_del_leaf_page_skip += from->cursor_tree_walk_del_leaf_page_skip;
    to->cursor_next_skip_total += from->cursor_next_skip_total;
    to->cursor_prev_skip_total += from->cursor_prev_skip_total;
    to->cursor_skip_hs_cur_position += from->cursor_skip_hs_cur_position;
    to->cursor_tree_walk_read_only_del_internal_page_skip +=
      from->cursor_tree_walk_read_only_del_internal_page_skip;
    to->cursor_tree_walk_inmem_del_page_skip += from->cursor_tree_walk_inmem_del_page_skip;
    to->cursor_tree_walk_ondisk_del_internal_page_skip +=
      from->cursor_tree_walk_ondisk_del_internal_page_skip;
    to->cursor_tree_walk_ondisk_del_page_skip += from->cursor_tree_walk_ondisk_del_page_skip;
    to->cursor_search_near_prefix_fast_paths += from->cursor_search_near_prefix_fast_paths;
    to->cursor_tree_walk_skip_lock_contended += from->cursor_tree_walk_skip_lock_contended;
    to->cursor_reposition_failed += from->cursor_reposition_failed;
    to->cursor_reposition += from->cursor_reposition;
    to->cursor_insert_bulk += from->cursor_insert_bulk;
    to->cursor_reopen += from->cursor_reopen;
    to->cursor_cache += from->cursor_cache;
    to->cursor_create += from->cursor_create;
    to->cursor_bound_error += from->cursor_bound_error;
    to->cursor_bounds_reset += from->cursor_bounds_reset;
    to->cursor_bounds_comparisons += from->cursor_bounds_comparisons;
    to->cursor_bounds_next_unpositioned += from->cursor_bounds_next_unpositioned;
    to->cursor_bounds_next_early_exit += from->cursor_bounds_next_early_exit;
    to->cursor_bounds_prev_unpositioned += from->cursor_bounds_prev_unpositioned;
    to->cursor_bounds_prev_early_exit += from->cursor_bounds_prev_early_exit;
    to->cursor_bounds_search_early_exit += from->cursor_bounds_search_early_exit;
    to->cursor_bounds_search_near_repositioned_cursor +=
      from->cursor_bounds_search_near_repositioned_cursor;
    to->cursor_cache_error += from->cursor_cache_error;
    to->cursor_close_error += from->cursor_close_error;
    to->cursor_compare_error += from->cursor_compare_error;
    to->cursor_equals_error += from->cursor_equals_error;
    to->cursor_get_key_error += from->cursor_get_key_error;
    to->cursor_get_value_error += from->cursor_get_value_error;
    to->cursor_insert_error += from->cursor_insert_error;
    to->cursor_largest_key_error += from->cursor_largest_key_error;
    to->cursor_modify_error += from->cursor_modify_error;
    to->cursor_next_error += from->cursor_next_error;
    to->cursor_next_hs_tombstone += from->cursor_next_hs_tombstone;
    to->cursor_next_skip_lt_100 += from->cursor_next_skip_lt_100;
    to->cursor_next_skip_ge_100 += from->cursor_next_skip_ge_100;
    to->cursor_next_random_error += from->cursor_next_random_error;
    to->cursor_next_raw_kv_batch += from->cursor_next_raw_kv_batch;
    to->cursor_next_raw_kv_batch_error += from->cursor_next_raw_kv_batch_error;
    to->cursor_prev_error += from->cursor_prev_error;
    to->cursor_prev_hs_tombstone += from->cursor_prev_hs_tombstone;
    to->cursor_prev_skip_ge_100 += from->cursor_prev_skip_ge_100;
    to->cursor_prev_skip_lt_100 += from->cursor_prev_skip_lt_100;
    to->cursor_reconfigure_error += from->cursor_reconfigure_error;
    to->cursor_remove_error += from->cursor_remove_error;
    to->cursor_reopen_error += from->cursor_reopen_error;
    to->cursor_reserve_error += from->cursor_reserve_error;
    to->cursor_reset_error += from->cursor_reset_error;
    to->cursor_search_error += from->cursor_search_error;
    to->cursor_search_near_error += from->cursor_search_near_error;
    to->cursor_update_error += from->cursor_update_error;
    to->cursor_insert += from->cursor_insert;
    to->cursor_insert_bytes += from->cursor_insert_bytes;
    to->cursor_modify += from->cursor_modify;
    to->cursor_modify_bytes += from->cursor_modify_bytes;
    to->cursor_modify_bytes_touch += from->cursor_modify_bytes_touch;
    to->cursor_next += from->cursor_next;
    to->cursor_next_raw_kv_batch_allocations += from->cursor_next_raw_kv_batch_allocations;
    to->cursor_next_raw_kv_batch_requested += from->cursor_next_raw_kv_batch_requested;
    to->cursor_next_raw_kv_batch_result += from->cursor_next_raw_kv_batch_result;
    to->cursor_open_count += from->cursor_open_count;
    to->cursor_open_time_user_usecs += from->cursor_open_time_user_usecs;
    to->cursor_open_time_internal_usecs += from->cursor_open_time_internal_usecs;
    to->cursor_restart += from->cursor_restart;
    to->cursor_prev += from->cursor_prev;
    to->cursor_truncate_fast_delete_fallback_in_memory +=
      from->cursor_truncate_fast_delete_fallback_in_memory;
    to->cursor_truncate_fast_delete_fallback_pages +=
      from->cursor_truncate_fast_delete_fallback_pages;
    to->cursor_truncate_fast_delete_pages += from->cursor_truncate_fast_delete_pages;
    to->cursor_truncate_fast_delete_pages_skipped_already_deleted +=
      from->cursor_truncate_fast_delete_pages_skipped_already_deleted;
    to->cursor_truncate_internal_bytes_dirtied += from->cursor_truncate_internal_bytes_dirtied;
    to->cursor_truncate_internal_pages_dirtied += from->cursor_truncate_internal_pages_dirtied;
    to->cursor_remove += from->cursor_remove;
    to->cursor_remove_bytes += from->cursor_remove_bytes;
    to->cursor_reserve += from->cursor_reserve;
    to->cursor_reset += from->cursor_reset;
    to->cursor_search += from->cursor_search;
    to->cursor_search_hs += from->cursor_search_hs;
    to->cursor_search_near += from->cursor_search_near;
    to->cursor_truncate += from->cursor_truncate;
    to->cursor_update += from->cursor_update;
    to->cursor_update_bytes += from->cursor_update_bytes;
    to->cursor_update_bytes_changed += from->cursor_update_bytes_changed;
    to->cursor_write_exceeds_disagg_page_limit += from->cursor_write_exceeds_disagg_page_limit;
    to->layered_curs_insert += from->layered_curs_insert;
    to->layered_curs_modify += from->layered_curs_modify;
    to->layered_curs_next += from->layered_curs_next;
    to->layered_curs_next_ingest += from->layered_curs_next_ingest;
    to->layered_curs_next_stable += from->layered_curs_next_stable;
    to->layered_curs_open_stable += from->layered_curs_open_stable;
    to->layered_curs_prev += from->layered_curs_prev;
    to->layered_curs_prev_ingest += from->layered_curs_prev_ingest;
    to->layered_curs_prev_stable += from->layered_curs_prev_stable;
    to->layered_curs_remove += from->layered_curs_remove;
    to->layered_curs_reopen_stable += from->layered_curs_reopen_stable;
    to->layered_curs_search_near += from->layered_curs_search_near;
    to->layered_curs_search_near_ingest += from->layered_curs_search_near_ingest;
    to->layered_curs_search_near_stable += from->layered_curs_search_near_stable;
    to->layered_curs_search += from->layered_curs_search;
    to->layered_curs_search_ingest += from->layered_curs_search_ingest;
    to->layered_curs_search_stable += from->layered_curs_search_stable;
    to->layered_curs_open_stable_ckpt_pickup_race +=
      from->layered_curs_open_stable_ckpt_pickup_race;
    to->layered_curs_open_stable_refused += from->layered_curs_open_stable_refused;
    to->layered_curs_open_stable_stepdown_race += from->layered_curs_open_stable_stepdown_race;
    to->layered_curs_update += from->layered_curs_update;
    to->layered_curs_restore_walk += from->layered_curs_restore_walk;
    to->layered_stable_live_open_refused += from->layered_stable_live_open_refused;
    to->layered_curs_stable_value_tombstone_prefix +=
      from->layered_curs_stable_value_tombstone_prefix;
    to->layered_curs_stable_value_tombstone_suffix +=
      from->layered_curs_stable_value_tombstone_suffix;
    to->layered_curs_stable_value_tombstone += from->layered_curs_stable_value_tombstone;
    to->layered_curs_stable_value_tombstone_x3 += from->layered_curs_stable_value_tombstone_x3;
    to->layered_table_manager_checkpoints += from->layered_table_manager_checkpoints;
    to->layered_curs_blind_remove_follower += from->layered_curs_blind_remove_follower;
    to->layered_curs_blind_remove_ingest_deleted += from->layered_curs_blind_remove_ingest_deleted;
    to->layered_table_manager_checkpoints_disagg_pick_up_failed +=
      from->layered_table_manager_checkpoints_disagg_pick_up_failed;
    to->layered_table_manager_checkpoints_disagg_pick_up_succeed +=
      from->layered_table_manager_checkpoints_disagg_pick_up_succeed;
    to->layered_truncate_ingest_tombstones_written +=
      from->layered_truncate_ingest_tombstones_written;
    to->layered_table_manager_logops_applied += from->layered_table_manager_logops_applied;
    to->layered_table_manager_logops_skipped += from->layered_table_manager_logops_skipped;
    to->layered_table_manager_skip_lsn += from->layered_table_manager_skip_lsn;
    to->layered_truncate_list_search_calls += from->layered_truncate_list_search_calls;
    to->layered_truncate_list_gc_runs += from->layered_truncate_list_gc_runs;
    to->layered_truncate_list_gc_entries_removed += from->layered_truncate_list_gc_entries_removed;
    to->layered_truncate_list_search_entries_walked +=
      from->layered_truncate_list_search_entries_walked;
    to->layered_truncate_list_gc_entries_examined +=
      from->layered_truncate_list_gc_entries_examined;
    to->layered_truncate_list_entries_inserted += from->layered_truncate_list_entries_inserted;
    to->layered_truncate_list_clear_entries_removed +=
      from->layered_truncate_list_clear_entries_removed;
    to->layered_truncate_list_rollback_entries_removed +=
      from->layered_truncate_list_rollback_entries_removed;
    to->layered_truncate_list_search_hits += from->layered_truncate_list_search_hits;
    to->layered_truncate_list_search_misses += from->layered_truncate_list_search_misses;
    to->layered_truncate_list_write_conflicts += from->layered_truncate_list_write_conflicts;
    to->rec_vlcs_emptied_pages += from->rec_vlcs_emptied_pages;
    to->rec_time_window_bytes_ts += from->rec_time_window_bytes_ts;
    to->rec_time_window_bytes_txn += from->rec_time_window_bytes_txn;
    to->rec_average_internal_page_delta_chain_length +=
      from->rec_average_internal_page_delta_chain_length;
    to->rec_average_leaf_page_delta_chain_length += from->rec_average_leaf_page_delta_chain_length;
    to->rec_page_mods_le5 += from->rec_page_mods_le5;
    to->rec_page_mods_le10 += from->rec_page_mods_le10;
    to->rec_page_mods_le20 += from->rec_page_mods_le20;
    to->rec_page_mods_le50 += from->rec_page_mods_le50;
    to->rec_page_mods_le100 += from->rec_page_mods_le100;
    to->rec_page_mods_le200 += from->rec_page_mods_le200;
    to->rec_page_mods_le500 += from->rec_page_mods_le500;
    to->rec_page_mods_gt500 += from->rec_page_mods_gt500;
    to->rec_hs_wrapup_next_prev_calls += from->rec_hs_wrapup_next_prev_calls;
    to->rec_deleted_ref_discarded += from->rec_deleted_ref_discarded;
    to->rec_dictionary += from->rec_dictionary;
    to->rec_free_page_id_due_to_failed_replacement_reconciliation +=
      from->rec_free_page_id_due_to_failed_replacement_reconciliation;
    to->rec_page_full_image_internal += from->rec_page_full_image_internal;
    to->rec_page_full_image_shared_hs_internal += from->rec_page_full_image_shared_hs_internal;
    to->rec_page_full_image_leaf += from->rec_page_full_image_leaf;
    to->rec_page_full_image_shared_hs_leaf += from->rec_page_full_image_shared_hs_leaf;
    to->rec_ingest_keep_prepare_rollback += from->rec_ingest_keep_prepare_rollback;
    to->rec_page_delta_internal_key_deleted += from->rec_page_delta_internal_key_deleted;
    to->rec_page_delta_internal_key_updated += from->rec_page_delta_internal_key_updated;
    to->rec_page_delta_internal += from->rec_page_delta_internal;
    to->rec_page_delta_shared_hs_internal += from->rec_page_delta_shared_hs_internal;
    to->rec_suffix_compression += from->rec_suffix_compression;
    to->rec_multiblock_internal += from->rec_multiblock_internal;
    to->rec_prefix_compression_delta += from->rec_prefix_compression_delta;
    to->rec_prefix_compression_full += from->rec_prefix_compression_full;
    to->rec_page_delta_leaf += from->rec_page_delta_leaf;
    to->rec_page_delta_shared_hs_leaf += from->rec_page_delta_shared_hs_leaf;
    to->rec_multiblock_leaf += from->rec_multiblock_leaf;
    to->rec_overflow_key_leaf += from->rec_overflow_key_leaf;
    to->rec_max_internal_page_deltas += from->rec_max_internal_page_deltas;
    to->rec_max_leaf_page_deltas += from->rec_max_leaf_page_deltas;
    if (from->rec_multiblock_max > to->rec_multiblock_max)
        to->rec_multiblock_max = from->rec_multiblock_max;
    to->rec_ingest_garbage_collection_keys_disk_image +=
      from->rec_ingest_garbage_collection_keys_disk_image;
    to->rec_ingest_garbage_collection_keys_update_chain +=
      from->rec_ingest_garbage_collection_keys_update_chain;
    to->rec_overflow_value += from->rec_overflow_value;
    to->rec_page_delta_rejected_chain_size += from->rec_page_delta_rejected_chain_size;
    to->rec_page_delta_rejected_invalid_page_id += from->rec_page_delta_rejected_invalid_page_id;
    to->rec_page_delta_rejected_max_consecutive_exceeded +=
      from->rec_page_delta_rejected_max_consecutive_exceeded;
    to->rec_page_delta_rejected_multiblock += from->rec_page_delta_rejected_multiblock;
    to->rec_page_delta_rejected_non_single_page += from->rec_page_delta_rejected_non_single_page;
    to->rec_page_delta_rejected_size_threshold += from->rec_page_delta_rejected_size_threshold;
    to->rec_page_delta_rejected_delete_threshold += from->rec_page_delta_rejected_delete_threshold;
    to->rec_page_delta_rejected_zero_entries += from->rec_page_delta_rejected_zero_entries;
    to->rec_page_delta_rejected_build_failed += from->rec_page_delta_rejected_build_failed;
    to->rec_pages += from->rec_pages;
    to->rec_pages_eviction += from->rec_pages_eviction;
    to->rec_pages_size_1MB_to_10MB += from->rec_pages_size_1MB_to_10MB;
    to->rec_pages_size_10MB_to_100MB += from->rec_pages_size_10MB_to_100MB;
    to->rec_pages_size_100MB_to_1GB += from->rec_pages_size_100MB_to_1GB;
    to->rec_pages_size_1GB_plus += from->rec_pages_size_1GB_plus;
    to->rec_page_delete += from->rec_page_delete;
    to->rec_page_delta_eligible += from->rec_page_delta_eligible;
    to->rec_time_aggr_newest_start_durable_ts += from->rec_time_aggr_newest_start_durable_ts;
    to->rec_time_aggr_newest_stop_durable_ts += from->rec_time_aggr_newest_stop_durable_ts;
    to->rec_time_aggr_newest_stop_ts += from->rec_time_aggr_newest_stop_ts;
    to->rec_time_aggr_newest_stop_txn += from->rec_time_aggr_newest_stop_txn;
    to->rec_time_aggr_newest_txn += from->rec_time_aggr_newest_txn;
    to->rec_time_aggr_oldest_start_ts += from->rec_time_aggr_oldest_start_ts;
    to->rec_time_aggr_prepared += from->rec_time_aggr_prepared;
    to->rec_time_window_pages_prepared += from->rec_time_window_pages_prepared;
    to->rec_time_window_pages_durable_start_ts += from->rec_time_window_pages_durable_start_ts;
    to->rec_time_window_pages_start_ts += from->rec_time_window_pages_start_ts;
    to->rec_time_window_pages_start_txn += from->rec_time_window_pages_start_txn;
    to->rec_time_window_pages_durable_stop_ts += from->rec_time_window_pages_durable_stop_ts;
    to->rec_time_window_pages_stop_ts += from->rec_time_window_pages_stop_ts;
    to->rec_time_window_pages_stop_txn += from->rec_time_window_pages_stop_txn;
    to->rec_pages_with_internal_deltas += from->rec_pages_with_internal_deltas;
    to->rec_pages_with_leaf_deltas += from->rec_pages_with_leaf_deltas;
    to->rec_time_window_prepared += from->rec_time_window_prepared;
    to->rec_time_window_durable_start_ts += from->rec_time_window_durable_start_ts;
    to->rec_time_window_start_ts += from->rec_time_window_start_ts;
    to->rec_time_window_start_txn += from->rec_time_window_start_txn;
    to->rec_time_window_durable_stop_ts += from->rec_time_window_durable_stop_ts;
    to->rec_time_window_stop_ts += from->rec_time_window_stop_ts;
    to->rec_time_window_stop_txn += from->rec_time_window_stop_txn;
    to->rec_skip_write += from->rec_skip_write;
    to->session_compact += from->session_compact;
    to->txn_read_race_prepare_commit += from->txn_read_race_prepare_commit;
    to->txn_read_overflow_remove += from->txn_read_overflow_remove;
    to->txn_read_race_prepare_update += from->txn_read_race_prepare_update;
    to->txn_rts_btrees_applied += from->txn_rts_btrees_applied;
    to->txn_rts_sweep_hs_keys_dryrun += from->txn_rts_sweep_hs_keys_dryrun;
    to->txn_rts_hs_stop_older_than_newer_start += from->txn_rts_hs_stop_older_than_newer_start;
    to->txn_rts_inconsistent_ckpt += from->txn_rts_inconsistent_ckpt;
    to->txn_rts_keys_removed += from->txn_rts_keys_removed;
    to->txn_rts_keys_restored += from->txn_rts_keys_restored;
    to->txn_rts_keys_removed_dryrun += from->txn_rts_keys_removed_dryrun;
    to->txn_rts_keys_restored_dryrun += from->txn_rts_keys_restored_dryrun;
    to->txn_rts_prepared_fast_truncate_dryrun += from->txn_rts_prepared_fast_truncate_dryrun;
    to->txn_rts_hs_restore_tombstones += from->txn_rts_hs_restore_tombstones;
    to->txn_rts_hs_restore_updates += from->txn_rts_hs_restore_updates;
    to->txn_rts_prepared_fast_truncate += from->txn_rts_prepared_fast_truncate;
    to->txn_rts_btrees_skipped += from->txn_rts_btrees_skipped;
    to->txn_rts_delete_rle_skipped += from->txn_rts_delete_rle_skipped;
    to->txn_rts_stable_rle_skipped += from->txn_rts_stable_rle_skipped;
    to->txn_rts_sweep_hs_keys += from->txn_rts_sweep_hs_keys;
    to->txn_rts_hs_restore_tombstones_dryrun += from->txn_rts_hs_restore_tombstones_dryrun;
    to->txn_rts_hs_restore_updates_dryrun += from->txn_rts_hs_restore_updates_dryrun;
    to->txn_rts_hs_removed += from->txn_rts_hs_removed;
    to->txn_rts_hs_removed_dryrun += from->txn_rts_hs_removed_dryrun;
    to->txn_update_conflict += from->txn_update_conflict;
}

void
__wt_stat_dsrc_aggregate(WT_DSRC_STATS **from, WT_DSRC_STATS *to)
{
    int64_t v;

    to->autocommit_readonly_retry += WT_STAT_DSRC_READ(from, autocommit_readonly_retry);
    to->autocommit_update_retry += WT_STAT_DSRC_READ(from, autocommit_update_retry);
    to->backup_blocks_compressed += WT_STAT_DSRC_READ(from, backup_blocks_compressed);
    to->backup_blocks_uncompressed += WT_STAT_DSRC_READ(from, backup_blocks_uncompressed);
    to->disagg_block_hs_byte_read += WT_STAT_DSRC_READ(from, disagg_block_hs_byte_read);
    to->disagg_block_hs_byte_write += WT_STAT_DSRC_READ(from, disagg_block_hs_byte_write);
    to->disagg_block_get += WT_STAT_DSRC_READ(from, disagg_block_get);
    to->disagg_block_get_cold += WT_STAT_DSRC_READ(from, disagg_block_get_cold);
    to->disagg_block_hs_get += WT_STAT_DSRC_READ(from, disagg_block_hs_get);
    to->disagg_block_plh_put_failed += WT_STAT_DSRC_READ(from, disagg_block_plh_put_failed);
    to->disagg_block_page_discard += WT_STAT_DSRC_READ(from, disagg_block_page_discard);
    to->disagg_block_put += WT_STAT_DSRC_READ(from, disagg_block_put);
    to->disagg_block_put_cold += WT_STAT_DSRC_READ(from, disagg_block_put_cold);
    to->disagg_block_hs_put += WT_STAT_DSRC_READ(from, disagg_block_hs_put);
    to->disagg_block_read_ahead_frontier +=
      WT_STAT_DSRC_READ(from, disagg_block_read_ahead_frontier);
    to->block_extension += WT_STAT_DSRC_READ(from, block_extension);
    to->block_alloc += WT_STAT_DSRC_READ(from, block_alloc);
    to->block_free += WT_STAT_DSRC_READ(from, block_free);
    to->block_checkpoint_size += WT_STAT_DSRC_READ(from, block_checkpoint_size);
    if ((v = WT_STAT_DSRC_READ(from, allocation_size)) > to->allocation_size)
        to->allocation_size = v;
    to->block_reuse_bytes += WT_STAT_DSRC_READ(from, block_reuse_bytes);
    if ((v = WT_STAT_DSRC_READ(from, block_magic)) > to->block_magic)
        to->block_magic = v;
    if ((v = WT_STAT_DSRC_READ(from, block_major)) > to->block_major)
        to->block_major = v;
    to->block_size += WT_STAT_DSRC_READ(from, block_size);
    if ((v = WT_STAT_DSRC_READ(from, block_minor)) > to->block_minor)
        to->block_minor = v;
    to->btree_size_deleted_key_bytes += WT_STAT_DSRC_READ(from, btree_size_deleted_key_bytes);
    to->btree_size_deleted_key_count += WT_STAT_DSRC_READ(from, btree_size_deleted_key_count);
    to->btree_size_deleted_value_bytes += WT_STAT_DSRC_READ(from, btree_size_deleted_value_bytes);
    to->btree_size_deleted_value_count += WT_STAT_DSRC_READ(from, btree_size_deleted_value_count);
    to->btree_size_internal_bytes += WT_STAT_DSRC_READ(from, btree_size_internal_bytes);
    to->btree_size_internal_pages += WT_STAT_DSRC_READ(from, btree_size_internal_pages);
    to->btree_size_key_bytes += WT_STAT_DSRC_READ(from, btree_size_key_bytes);
    to->btree_size_key_count += WT_STAT_DSRC_READ(from, btree_size_key_count);
    to->btree_size_leaf_bytes += WT_STAT_DSRC_READ(from, btree_size_leaf_bytes);
    to->btree_size_leaf_hist_0 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_0);
    to->btree_size_leaf_hist_1 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_1);
    to->btree_size_leaf_hist_2 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_2);
    to->btree_size_leaf_hist_3 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_3);
    to->btree_size_leaf_hist_4 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_4);
    to->btree_size_leaf_hist_5 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_5);
    to->btree_size_leaf_hist_6 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_6);
    to->btree_size_leaf_hist_7 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_7);
    to->btree_size_leaf_hist_8 += WT_STAT_DSRC_READ(from, btree_size_leaf_hist_8);
    if ((v = WT_STAT_DSRC_READ(from, btree_size_leaf_hist_buckets)) >
      to->btree_size_leaf_hist_buckets)
        to->btree_size_leaf_hist_buckets = v;
    if ((v = WT_STAT_DSRC_READ(from, btree_size_leaf_hist_ceiling)) >
      to->btree_size_leaf_hist_ceiling)
        to->btree_size_leaf_hist_ceiling = v;
    to->btree_size_leaf_pages += WT_STAT_DSRC_READ(from, btree_size_leaf_pages);
    to->btree_size_overflow_bytes += WT_STAT_DSRC_READ(from, btree_size_overflow_bytes);
    to->btree_size_overflow_pages += WT_STAT_DSRC_READ(from, btree_size_overflow_pages);
    to->btree_size_no_image_pages += WT_STAT_DSRC_READ(from, btree_size_no_image_pages);
    to->btree_size_value_bytes += WT_STAT_DSRC_READ(from, btree_size_value_bytes);
    to->btree_size_value_count += WT_STAT_DSRC_READ(from, btree_size_value_count);
    to->btree_checkpoint_generation += WT_STAT_DSRC_READ(from, btree_checkpoint_generation);
    to->btree_clean_checkpoint_timer += WT_STAT_DSRC_READ(from, btree_clean_checkpoint_timer);
    to->btree_compact_pages_selected_inmem +=
      WT_STAT_DSRC_READ(from, btree_compact_pages_selected_inmem);
    to->btree_compact_pages_reviewed += WT_STAT_DSRC_READ(from, btree_compact_pages_reviewed);
    to->btree_compact_pages_rewritten += WT_STAT_DSRC_READ(from, btree_compact_pages_rewritten);
    to->btree_compact_pages_skipped += WT_STAT_DSRC_READ(from, btree_compact_pages_skipped);
    to->btree_compact_bytes_rewritten_expected +=
      WT_STAT_DSRC_READ(from, btree_compact_bytes_rewritten_expected);
    to->btree_compact_pages_rewritten_expected +=
      WT_STAT_DSRC_READ(from, btree_compact_pages_rewritten_expected);
    to->btree_checkpoint_pages_reconciled +=
      WT_STAT_DSRC_READ(from, btree_checkpoint_pages_reconciled);
    to->btree_compact_skipped += WT_STAT_DSRC_READ(from, btree_compact_skipped);
    to->btree_column_internal += WT_STAT_DSRC_READ(from, btree_column_internal);
    to->btree_column_rle += WT_STAT_DSRC_READ(from, btree_column_rle);
    to->btree_column_deleted += WT_STAT_DSRC_READ(from, btree_column_deleted);
    to->btree_column_variable += WT_STAT_DSRC_READ(from, btree_column_variable);
    if ((v = WT_STAT_DSRC_READ(from, btree_fixed_len)) > to->btree_fixed_len)
        to->btree_fixed_len = v;
    if ((v = WT_STAT_DSRC_READ(from, btree_maxintlpage)) > to->btree_maxintlpage)
        to->btree_maxintlpage = v;
    if ((v = WT_STAT_DSRC_READ(from, btree_maxleafkey)) > to->btree_maxleafkey)
        to->btree_maxleafkey = v;
    if ((v = WT_STAT_DSRC_READ(from, btree_maxleafpage)) > to->btree_maxleafpage)
        to->btree_maxleafpage = v;
    if ((v = WT_STAT_DSRC_READ(from, btree_maxleafvalue)) > to->btree_maxleafvalue)
        to->btree_maxleafvalue = v;
    if ((v = WT_STAT_DSRC_READ(from, btree_maximum_depth)) > to->btree_maximum_depth)
        to->btree_maximum_depth = v;
    to->btree_entries += WT_STAT_DSRC_READ(from, btree_entries);
    to->btree_obsolete_ondisk_kv_bytes += WT_STAT_DSRC_READ(from, btree_obsolete_ondisk_kv_bytes);
    to->btree_obsolete_ondisk_kv_bytes_mixed +=
      WT_STAT_DSRC_READ(from, btree_obsolete_ondisk_kv_bytes_mixed);
    to->btree_overflow += WT_STAT_DSRC_READ(from, btree_overflow);
    to->btree_obsolete_ondisk_kv_analyzed +=
      WT_STAT_DSRC_READ(from, btree_obsolete_ondisk_kv_analyzed);
    to->btree_obsolete_ondisk_kv_pages += WT_STAT_DSRC_READ(from, btree_obsolete_ondisk_kv_pages);
    to->btree_row_empty_values += WT_STAT_DSRC_READ(from, btree_row_empty_values);
    to->btree_row_internal += WT_STAT_DSRC_READ(from, btree_row_internal);
    to->btree_row_leaf_avg_entries += WT_STAT_DSRC_READ(from, btree_row_leaf_avg_entries);
    to->btree_row_leaf += WT_STAT_DSRC_READ(from, btree_row_leaf);
    to->btree_row_leaf_pages += WT_STAT_DSRC_READ(from, btree_row_leaf_pages);
    to->btree_checkpoint_reconcile_duration +=
      WT_STAT_DSRC_READ(from, btree_checkpoint_reconcile_duration);
    to->cache_eviction_app_threads_fill_ratio_lt_25 +=
      WT_STAT_DSRC_READ(from, cache_eviction_app_threads_fill_ratio_lt_25);
    to->cache_eviction_app_threads_fill_ratio_25_50 +=
      WT_STAT_DSRC_READ(from, cache_eviction_app_threads_fill_ratio_25_50);
    to->cache_eviction_app_threads_fill_ratio_50_75 +=
      WT_STAT_DSRC_READ(from, cache_eviction_app_threads_fill_ratio_50_75);
    to->cache_eviction_app_threads_fill_ratio_gt_75 +=
      WT_STAT_DSRC_READ(from, cache_eviction_app_threads_fill_ratio_gt_75);
    to->cache_eviction_app_threads_skip_updates_dirty_page +=
      WT_STAT_DSRC_READ(from, cache_eviction_app_threads_skip_updates_dirty_page);
    to->cache_bytes_inuse += WT_STAT_DSRC_READ(from, cache_bytes_inuse);
    to->cache_bytes_dirty_total += WT_STAT_DSRC_READ(from, cache_bytes_dirty_total);
    to->cache_bytes_read += WT_STAT_DSRC_READ(from, cache_bytes_read);
    to->cache_read_trimmed_bytes += WT_STAT_DSRC_READ(from, cache_read_trimmed_bytes);
    to->cache_bytes_write += WT_STAT_DSRC_READ(from, cache_bytes_write);
    to->cache_eviction_blocked_checkpoint +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_checkpoint);
    to->cache_eviction_blocked_checkpoint_hs +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_checkpoint_hs);
    to->cache_write_restore_scrub_skipped_dirty +=
      WT_STAT_DSRC_READ(from, cache_write_restore_scrub_skipped_dirty);
    to->eviction_fail += WT_STAT_DSRC_READ(from, eviction_fail);
    to->cache_eviction_blocked_disagg_dirty_internal_page +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_disagg_dirty_internal_page);
    to->cache_eviction_blocked_no_ts_checkpoint_race_1 +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_no_ts_checkpoint_race_1);
    to->cache_eviction_blocked_no_ts_checkpoint_race_2 +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_no_ts_checkpoint_race_2);
    to->cache_eviction_blocked_no_ts_checkpoint_race_3 +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_no_ts_checkpoint_race_3);
    to->cache_eviction_blocked_no_ts_checkpoint_race_4 +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_no_ts_checkpoint_race_4);
    to->cache_eviction_blocked_remove_hs_race_with_checkpoint +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_remove_hs_race_with_checkpoint);
    to->cache_eviction_blocked_no_progress +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_no_progress);
    to->cache_eviction_blocked_prefetched +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_prefetched);
    to->cache_eviction_pages_queued_updates +=
      WT_STAT_DSRC_READ(from, cache_eviction_pages_queued_updates);
    to->cache_eviction_pages_queued_clean +=
      WT_STAT_DSRC_READ(from, cache_eviction_pages_queued_clean);
    to->cache_eviction_pages_queued_dirty +=
      WT_STAT_DSRC_READ(from, cache_eviction_pages_queued_dirty);
    to->cache_eviction_pages_seen_updates +=
      WT_STAT_DSRC_READ(from, cache_eviction_pages_seen_updates);
    to->cache_eviction_pages_seen_clean += WT_STAT_DSRC_READ(from, cache_eviction_pages_seen_clean);
    to->cache_eviction_pages_seen_dirty += WT_STAT_DSRC_READ(from, cache_eviction_pages_seen_dirty);
    to->eviction_walk_passes += WT_STAT_DSRC_READ(from, eviction_walk_passes);
    to->cache_eviction_target_page_lt10 += WT_STAT_DSRC_READ(from, cache_eviction_target_page_lt10);
    to->cache_eviction_target_page_lt32 += WT_STAT_DSRC_READ(from, cache_eviction_target_page_lt32);
    to->cache_eviction_target_page_ge128 +=
      WT_STAT_DSRC_READ(from, cache_eviction_target_page_ge128);
    to->cache_eviction_target_page_lt64 += WT_STAT_DSRC_READ(from, cache_eviction_target_page_lt64);
    to->cache_eviction_target_page_lt128 +=
      WT_STAT_DSRC_READ(from, cache_eviction_target_page_lt128);
    to->cache_eviction_target_page_reduced +=
      WT_STAT_DSRC_READ(from, cache_eviction_target_page_reduced);
    to->cache_eviction_blocked_prune_timestamp +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_prune_timestamp);
    to->cache_eviction_blocked_hazard += WT_STAT_DSRC_READ(from, cache_eviction_blocked_hazard);
    to->cache_eviction_hs_cursor_not_cached +=
      WT_STAT_DSRC_READ(from, cache_eviction_hs_cursor_not_cached);
    to->cache_hs_insert += WT_STAT_DSRC_READ(from, cache_hs_insert);
    to->cache_hs_insert_restart += WT_STAT_DSRC_READ(from, cache_hs_insert_restart);
    to->cache_hs_key_processed += WT_STAT_DSRC_READ(from, cache_hs_key_processed);
    to->cache_hs_read += WT_STAT_DSRC_READ(from, cache_hs_read);
    to->cache_hs_read_miss += WT_STAT_DSRC_READ(from, cache_hs_read_miss);
    to->cache_hs_read_squash += WT_STAT_DSRC_READ(from, cache_hs_read_squash);
    to->cache_hs_order_lose_durable_timestamp +=
      WT_STAT_DSRC_READ(from, cache_hs_order_lose_durable_timestamp);
    to->cache_hs_key_truncate_rts_unstable +=
      WT_STAT_DSRC_READ(from, cache_hs_key_truncate_rts_unstable);
    to->cache_hs_key_truncate_rts += WT_STAT_DSRC_READ(from, cache_hs_key_truncate_rts);
    to->cache_hs_btree_truncate += WT_STAT_DSRC_READ(from, cache_hs_btree_truncate);
    to->cache_hs_key_truncate += WT_STAT_DSRC_READ(from, cache_hs_key_truncate);
    to->cache_hs_order_remove += WT_STAT_DSRC_READ(from, cache_hs_order_remove);
    to->cache_hs_key_truncate_onpage_removal +=
      WT_STAT_DSRC_READ(from, cache_hs_key_truncate_onpage_removal);
    to->cache_hs_btree_truncate_dryrun += WT_STAT_DSRC_READ(from, cache_hs_btree_truncate_dryrun);
    to->cache_hs_key_truncate_rts_unstable_dryrun +=
      WT_STAT_DSRC_READ(from, cache_hs_key_truncate_rts_unstable_dryrun);
    to->cache_hs_key_truncate_rts_dryrun +=
      WT_STAT_DSRC_READ(from, cache_hs_key_truncate_rts_dryrun);
    to->cache_hs_update_processed += WT_STAT_DSRC_READ(from, cache_hs_update_processed);
    to->cache_hs_order_reinsert += WT_STAT_DSRC_READ(from, cache_hs_order_reinsert);
    to->cache_hs_write_squash += WT_STAT_DSRC_READ(from, cache_hs_write_squash);
    to->cache_inmem_splittable += WT_STAT_DSRC_READ(from, cache_inmem_splittable);
    to->cache_inmem_split += WT_STAT_DSRC_READ(from, cache_inmem_split);
    to->cache_inmem_split_ingest += WT_STAT_DSRC_READ(from, cache_inmem_split_ingest);
    to->cache_eviction_blocked_internal_page_split +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_internal_page_split);
    to->cache_eviction_internal += WT_STAT_DSRC_READ(from, cache_eviction_internal);
    to->cache_read_internal += WT_STAT_DSRC_READ(from, cache_read_internal);
    to->cache_eviction_split_internal += WT_STAT_DSRC_READ(from, cache_eviction_split_internal);
    to->cache_read_leaf += WT_STAT_DSRC_READ(from, cache_read_leaf);
    to->cache_eviction_split_leaf += WT_STAT_DSRC_READ(from, cache_eviction_split_leaf);
    to->cache_eviction_random_sample_inmem_root +=
      WT_STAT_DSRC_READ(from, cache_eviction_random_sample_inmem_root);
    to->cache_eviction_dirty += WT_STAT_DSRC_READ(from, cache_eviction_dirty);
    to->cache_eviction_blocked_multi_block_reconciliation_during_checkpoint +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_multi_block_reconciliation_during_checkpoint);
    to->cache_read_internal_delta += WT_STAT_DSRC_READ(from, cache_read_internal_delta);
    to->cache_read_leaf_delta += WT_STAT_DSRC_READ(from, cache_read_leaf_delta);
    to->cache_eviction_trigger_dirty_reached +=
      WT_STAT_DSRC_READ(from, cache_eviction_trigger_dirty_reached);
    to->cache_eviction_trigger_reached += WT_STAT_DSRC_READ(from, cache_eviction_trigger_reached);
    to->cache_eviction_trigger_updates_reached +=
      WT_STAT_DSRC_READ(from, cache_eviction_trigger_updates_reached);
    to->cache_cas_btree_max_lsn_race += WT_STAT_DSRC_READ(from, cache_cas_btree_max_lsn_race);
    to->cache_obsolete_updates_removed += WT_STAT_DSRC_READ(from, cache_obsolete_updates_removed);
    to->cache_eviction_blocked_overflow_keys +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_overflow_keys);
    to->cache_read_overflow += WT_STAT_DSRC_READ(from, cache_read_overflow);
    to->cache_eviction_blocked_materialization +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_materialization);
    to->cache_eviction_blocked_disagg_next_checkpoint +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_disagg_next_checkpoint);
    to->cache_eviction_deepen += WT_STAT_DSRC_READ(from, cache_eviction_deepen);
    to->cache_write_hs += WT_STAT_DSRC_READ(from, cache_write_hs);
    to->cache_eviction_dirty_obsolete_tw +=
      WT_STAT_DSRC_READ(from, cache_eviction_dirty_obsolete_tw);
    to->cache_eviction_ahead_of_last_materialized_lsn +=
      WT_STAT_DSRC_READ(from, cache_eviction_ahead_of_last_materialized_lsn);
    to->cache_read += WT_STAT_DSRC_READ(from, cache_read);
    to->cache_read_deleted += WT_STAT_DSRC_READ(from, cache_read_deleted);
    to->cache_read_deleted_prepared += WT_STAT_DSRC_READ(from, cache_read_deleted_prepared);
    to->cache_read_checkpoint += WT_STAT_DSRC_READ(from, cache_read_checkpoint);
    to->cache_read_trimmed += WT_STAT_DSRC_READ(from, cache_read_trimmed);
    to->cache_pages_requested += WT_STAT_DSRC_READ(from, cache_pages_requested);
    to->cache_pages_prefetch += WT_STAT_DSRC_READ(from, cache_pages_prefetch);
    to->cache_pages_requested_internal += WT_STAT_DSRC_READ(from, cache_pages_requested_internal);
    to->cache_pages_requested_leaf += WT_STAT_DSRC_READ(from, cache_pages_requested_leaf);
    to->cache_pages_requested_hs += WT_STAT_DSRC_READ(from, cache_pages_requested_hs);
    to->cache_eviction_pages_seen += WT_STAT_DSRC_READ(from, cache_eviction_pages_seen);
    to->cache_eviction_multiblock_checkpoint_flagged +=
      WT_STAT_DSRC_READ(from, cache_eviction_multiblock_checkpoint_flagged);
    to->cache_eviction_multiblock_split_re_reconciled +=
      WT_STAT_DSRC_READ(from, cache_eviction_multiblock_split_re_reconciled);
    to->cache_write += WT_STAT_DSRC_READ(from, cache_write);
    to->cache_write_restore_scrub_checkpoint +=
      WT_STAT_DSRC_READ(from, cache_write_restore_scrub_checkpoint);
    to->cache_write_restore_invisible += WT_STAT_DSRC_READ(from, cache_write_restore_invisible);
    to->cache_write_restore_scrub += WT_STAT_DSRC_READ(from, cache_write_restore_scrub);
    to->cache_eviction_blocked_precise_checkpoint +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_precise_checkpoint);
    to->cache_evict_split_failed_lock += WT_STAT_DSRC_READ(from, cache_evict_split_failed_lock);
    to->cache_eviction_blocked_recently_modified +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_recently_modified);
    to->cache_scrub_restore += WT_STAT_DSRC_READ(from, cache_scrub_restore);
    to->cache_reverse_splits += WT_STAT_DSRC_READ(from, cache_reverse_splits);
    to->cache_reverse_splits_skipped_vlcs +=
      WT_STAT_DSRC_READ(from, cache_reverse_splits_skipped_vlcs);
    to->cache_eviction_hs_shared_cursor_not_cached +=
      WT_STAT_DSRC_READ(from, cache_eviction_hs_shared_cursor_not_cached);
    to->cache_read_delta_updates += WT_STAT_DSRC_READ(from, cache_read_delta_updates);
    to->cache_read_restored_tombstone_bytes +=
      WT_STAT_DSRC_READ(from, cache_read_restored_tombstone_bytes);
    to->cache_hs_insert_full_update += WT_STAT_DSRC_READ(from, cache_hs_insert_full_update);
    to->cache_hs_insert_reverse_modify += WT_STAT_DSRC_READ(from, cache_hs_insert_reverse_modify);
    to->cache_bytes_dirty += WT_STAT_DSRC_READ(from, cache_bytes_dirty);
    to->cache_bytes_dirty_internal += WT_STAT_DSRC_READ(from, cache_bytes_dirty_internal);
    to->cache_bytes_dirty_leaf += WT_STAT_DSRC_READ(from, cache_bytes_dirty_leaf);
    to->cache_eviction_blocked_uncommitted_truncate +=
      WT_STAT_DSRC_READ(from, cache_eviction_blocked_uncommitted_truncate);
    to->cache_eviction_clean += WT_STAT_DSRC_READ(from, cache_eviction_clean);
    to->cache_state_gen_avg_gap += WT_STAT_DSRC_READ(from, cache_state_gen_avg_gap);
    to->cache_state_avg_written_size += WT_STAT_DSRC_READ(from, cache_state_avg_written_size);
    to->cache_state_avg_visited_age += WT_STAT_DSRC_READ(from, cache_state_avg_visited_age);
    to->cache_state_avg_unvisited_age += WT_STAT_DSRC_READ(from, cache_state_avg_unvisited_age);
    to->cache_state_pages_clean += WT_STAT_DSRC_READ(from, cache_state_pages_clean);
    to->cache_state_gen_current += WT_STAT_DSRC_READ(from, cache_state_gen_current);
    to->cache_state_pages_dirty += WT_STAT_DSRC_READ(from, cache_state_pages_dirty);
    to->cache_state_root_entries += WT_STAT_DSRC_READ(from, cache_state_root_entries);
    to->cache_state_pages_internal += WT_STAT_DSRC_READ(from, cache_state_pages_internal);
    to->cache_state_pages_leaf += WT_STAT_DSRC_READ(from, cache_state_pages_leaf);
    to->cache_state_gen_max_gap += WT_STAT_DSRC_READ(from, cache_state_gen_max_gap);
    to->cache_state_max_pagesize += WT_STAT_DSRC_READ(from, cache_state_max_pagesize);
    to->cache_state_min_written_size += WT_STAT_DSRC_READ(from, cache_state_min_written_size);
    to->cache_state_unvisited_count += WT_STAT_DSRC_READ(from, cache_state_unvisited_count);
    to->cache_state_smaller_alloc_size += WT_STAT_DSRC_READ(from, cache_state_smaller_alloc_size);
    to->cache_state_memory += WT_STAT_DSRC_READ(from, cache_state_memory);
    to->cache_state_queued += WT_STAT_DSRC_READ(from, cache_state_queued);
    to->cache_state_not_queueable += WT_STAT_DSRC_READ(from, cache_state_not_queueable);
    to->cache_state_refs_skipped += WT_STAT_DSRC_READ(from, cache_state_refs_skipped);
    to->cache_state_root_size += WT_STAT_DSRC_READ(from, cache_state_root_size);
    to->cache_state_pages += WT_STAT_DSRC_READ(from, cache_state_pages);
    to->checkpoint_cleanup_pages_deleted_not_visible_all +=
      WT_STAT_DSRC_READ(from, checkpoint_cleanup_pages_deleted_not_visible_all);
    to->checkpoint_cleanup_pages_evict += WT_STAT_DSRC_READ(from, checkpoint_cleanup_pages_evict);
    to->checkpoint_cleanup_pages_obsolete_tw +=
      WT_STAT_DSRC_READ(from, checkpoint_cleanup_pages_obsolete_tw);
    to->checkpoint_cleanup_pages_read_reclaim_space +=
      WT_STAT_DSRC_READ(from, checkpoint_cleanup_pages_read_reclaim_space);
    to->checkpoint_cleanup_pages_read_obsolete_tw +=
      WT_STAT_DSRC_READ(from, checkpoint_cleanup_pages_read_obsolete_tw);
    to->checkpoint_cleanup_pages_removed +=
      WT_STAT_DSRC_READ(from, checkpoint_cleanup_pages_removed);
    to->checkpoint_cleanup_pages_walk_skipped +=
      WT_STAT_DSRC_READ(from, checkpoint_cleanup_pages_walk_skipped);
    to->checkpoint_cleanup_pages_visited +=
      WT_STAT_DSRC_READ(from, checkpoint_cleanup_pages_visited);
    to->checkpoint_snapshot_acquired += WT_STAT_DSRC_READ(from, checkpoint_snapshot_acquired);
    to->compress_precomp_intl_max_page_size +=
      WT_STAT_DSRC_READ(from, compress_precomp_intl_max_page_size);
    to->compress_precomp_leaf_max_page_size +=
      WT_STAT_DSRC_READ(from, compress_precomp_leaf_max_page_size);
    to->compress_write_fail += WT_STAT_DSRC_READ(from, compress_write_fail);
    to->compress_write_too_small += WT_STAT_DSRC_READ(from, compress_write_too_small);
    to->compress_read += WT_STAT_DSRC_READ(from, compress_read);
    to->compress_read_ratio_hist_max += WT_STAT_DSRC_READ(from, compress_read_ratio_hist_max);
    to->compress_read_ratio_hist_2 += WT_STAT_DSRC_READ(from, compress_read_ratio_hist_2);
    to->compress_read_ratio_hist_4 += WT_STAT_DSRC_READ(from, compress_read_ratio_hist_4);
    to->compress_read_ratio_hist_8 += WT_STAT_DSRC_READ(from, compress_read_ratio_hist_8);
    to->compress_read_ratio_hist_16 += WT_STAT_DSRC_READ(from, compress_read_ratio_hist_16);
    to->compress_read_ratio_hist_32 += WT_STAT_DSRC_READ(from, compress_read_ratio_hist_32);
    to->compress_read_ratio_hist_64 += WT_STAT_DSRC_READ(from, compress_read_ratio_hist_64);
    to->compress_write += WT_STAT_DSRC_READ(from, compress_write);
    to->compress_write_ratio_hist_max += WT_STAT_DSRC_READ(from, compress_write_ratio_hist_max);
    to->compress_write_ratio_hist_2 += WT_STAT_DSRC_READ(from, compress_write_ratio_hist_2);
    to->compress_write_ratio_hist_4 += WT_STAT_DSRC_READ(from, compress_write_ratio_hist_4);
    to->compress_write_ratio_hist_8 += WT_STAT_DSRC_READ(from, compress_write_ratio_hist_8);
    to->compress_write_ratio_hist_16 += WT_STAT_DSRC_READ(from, compress_write_ratio_hist_16);
    to->compress_write_ratio_hist_32 += WT_STAT_DSRC_READ(from, compress_write_ratio_hist_32);
    to->compress_write_ratio_hist_64 += WT_STAT_DSRC_READ(from, compress_write_ratio_hist_64);
    to->cursor_tree_walk_del_leaf_page_skip +=
      WT_STAT_DSRC_READ(from, cursor_tree_walk_del_leaf_page_skip);
    to->cursor_next_skip_total += WT_STAT_DSRC_READ(from, cursor_next_skip_total);
    to->cursor_prev_skip_total += WT_STAT_DSRC_READ(from, cursor_prev_skip_total);
    to->cursor_skip_hs_cur_position += WT_STAT_DSRC_READ(from, cursor_skip_hs_cur_position);
    to->cursor_tree_walk_read_only_del_internal_page_skip +=
      WT_STAT_DSRC_READ(from, cursor_tree_walk_read_only_del_internal_page_skip);
    to->cursor_tree_walk_inmem_del_page_skip +=
      WT_STAT_DSRC_READ(from, cursor_tree_walk_inmem_del_page_skip);
    to->cursor_tree_walk_ondisk_del_internal_page_skip +=
      WT_STAT_DSRC_READ(from, cursor_tree_walk_ondisk_del_internal_page_skip);
    to->cursor_tree_walk_ondisk_del_page_skip +=
      WT_STAT_DSRC_READ(from, cursor_tree_walk_ondisk_del_page_skip);
    to->cursor_search_near_prefix_fast_paths +=
      WT_STAT_DSRC_READ(from, cursor_search_near_prefix_fast_paths);
    to->cursor_tree_walk_skip_lock_contended +=
      WT_STAT_DSRC_READ(from, cursor_tree_walk_skip_lock_contended);
    to->cursor_reposition_failed += WT_STAT_DSRC_READ(from, cursor_reposition_failed);
    to->cursor_reposition += WT_STAT_DSRC_READ(from, cursor_reposition);
    to->cursor_insert_bulk += WT_STAT_DSRC_READ(from, cursor_insert_bulk);
    to->cursor_reopen += WT_STAT_DSRC_READ(from, cursor_reopen);
    to->cursor_cache += WT_STAT_DSRC_READ(from, cursor_cache);
    to->cursor_create += WT_STAT_DSRC_READ(from, cursor_create);
    to->cursor_bound_error += WT_STAT_DSRC_READ(from, cursor_bound_error);
    to->cursor_bounds_reset += WT_STAT_DSRC_READ(from, cursor_bounds_reset);
    to->cursor_bounds_comparisons += WT_STAT_DSRC_READ(from, cursor_bounds_comparisons);
    to->cursor_bounds_next_unpositioned += WT_STAT_DSRC_READ(from, cursor_bounds_next_unpositioned);
    to->cursor_bounds_next_early_exit += WT_STAT_DSRC_READ(from, cursor_bounds_next_early_exit);
    to->cursor_bounds_prev_unpositioned += WT_STAT_DSRC_READ(from, cursor_bounds_prev_unpositioned);
    to->cursor_bounds_prev_early_exit += WT_STAT_DSRC_READ(from, cursor_bounds_prev_early_exit);
    to->cursor_bounds_search_early_exit += WT_STAT_DSRC_READ(from, cursor_bounds_search_early_exit);
    to->cursor_bounds_search_near_repositioned_cursor +=
      WT_STAT_DSRC_READ(from, cursor_bounds_search_near_repositioned_cursor);
    to->cursor_cache_error += WT_STAT_DSRC_READ(from, cursor_cache_error);
    to->cursor_close_error += WT_STAT_DSRC_READ(from, cursor_close_error);
    to->cursor_compare_error += WT_STAT_DSRC_READ(from, cursor_compare_error);
    to->cursor_equals_error += WT_STAT_DSRC_READ(from, cursor_equals_error);
    to->cursor_get_key_error += WT_STAT_DSRC_READ(from, cursor_get_key_error);
    to->cursor_get_value_error += WT_STAT_DSRC_READ(from, cursor_get_value_error);
    to->cursor_insert_error += WT_STAT_DSRC_READ(from, cursor_insert_error);
    to->cursor_largest_key_error += WT_STAT_DSRC_READ(from, cursor_largest_key_error);
    to->cursor_modify_error += WT_STAT_DSRC_READ(from, cursor_modify_error);
    to->cursor_next_error += WT_STAT_DSRC_READ(from, cursor_next_error);
    to->cursor_next_hs_tombstone += WT_STAT_DSRC_READ(from, cursor_next_hs_tombstone);
    to->cursor_next_skip_lt_100 += WT_STAT_DSRC_READ(from, cursor_next_skip_lt_100);
    to->cursor_next_skip_ge_100 += WT_STAT_DSRC_READ(from, cursor_next_skip_ge_100);
    to->cursor_next_random_error += WT_STAT_DSRC_READ(from, cursor_next_random_error);
    to->cursor_next_raw_kv_batch += WT_STAT_DSRC_READ(from, cursor_next_raw_kv_batch);
    to->cursor_next_raw_kv_batch_error += WT_STAT_DSRC_READ(from, cursor_next_raw_kv_batch_error);
    to->cursor_prev_error += WT_STAT_DSRC_READ(from, cursor_prev_error);
    to->cursor_prev_hs_tombstone += WT_STAT_DSRC_READ(from, cursor_prev_hs_tombstone);
    to->cursor_prev_skip_ge_100 += WT_STAT_DSRC_READ(from, cursor_prev_skip_ge_100);
    to->cursor_prev_skip_lt_100 += WT_STAT_DSRC_READ(from, cursor_prev_skip_lt_100);
    to->cursor_reconfigure_error += WT_STAT_DSRC_READ(from, cursor_reconfigure_error);
    to->cursor_remove_error += WT_STAT_DSRC_READ(from, cursor_remove_error);
    to->cursor_reopen_error += WT_STAT_DSRC_READ(from, cursor_reopen_error);
    to->cursor_reserve_error += WT_STAT_DSRC_READ(from, cursor_reserve_error);
    to->cursor_reset_error += WT_STAT_DSRC_READ(from, cursor_reset_error);
    to->cursor_search_error += WT_STAT_DSRC_READ(from, cursor_search_error);
    to->cursor_search_near_error += WT_STAT_DSRC_READ(from, cursor_search_near_error);
    to->cursor_update_error += WT_STAT_DSRC_READ(from, cursor_update_error);
    to->cursor_insert += WT_STAT_DSRC_READ(from, cursor_insert);
    to->cursor_insert_bytes += WT_STAT_DSRC_READ(from, cursor_insert_bytes);
    to->cursor_modify += WT_STAT_DSRC_READ(from, cursor_modify);
    to->cursor_modify_bytes += WT_STAT_DSRC_READ(from, cursor_modify_bytes);
    to->cursor_modify_bytes_touch += WT_STAT_DSRC_READ(from, cursor_modify_bytes_touch);
    to->cursor_next += WT_STAT_DSRC_READ(from, cursor_next);
    to->cursor_next_raw_kv_batch_allocations +=
      WT_STAT_DSRC_READ(from, cursor_next_raw_kv_batch_allocations);
    to->cursor_next_raw_kv_batch_requested +=
      WT_STAT_DSRC_READ(from, cursor_next_raw_kv_batch_requested);
    to->cursor_next_raw_kv_batch_result += WT_STAT_DSRC_READ(from, cursor_next_raw_kv_batch_result);
    to->cursor_open_count += WT_STAT_DSRC_READ(from, cursor_open_count);
    to->cursor_open_time_user_usecs += WT_STAT_DSRC_READ(from, cursor_open_time_user_usecs);
    to->cursor_open_time_internal_usecs += WT_STAT_DSRC_READ(from, cursor_open_time_internal_usecs);
    to->cursor_restart += WT_STAT_DSRC_READ(from, cursor_restart);
    to->cursor_prev += WT_STAT_DSRC_READ(from, cursor_prev);
    to->cursor_truncate_fast_delete_fallback_in_memory +=
      WT_STAT_DSRC_READ(from, cursor_truncate_fast_delete_fallback_in_memory);
    to->cursor_truncate_fast_delete_fallback_pages +=
      WT_STAT_DSRC_READ(from, cursor_truncate_fast_delete_fallback_pages);
    to->cursor_truncate_fast_delete_pages +=
      WT_STAT_DSRC_READ(from, cursor_truncate_fast_delete_pages);
    to->cursor_truncate_fast_delete_pages_skipped_already_deleted +=
      WT_STAT_DSRC_READ(from, cursor_truncate_fast_delete_pages_skipped_already_deleted);
    to->cursor_truncate_internal_bytes_dirtied +=
      WT_STAT_DSRC_READ(from, cursor_truncate_internal_bytes_dirtied);
    to->cursor_truncate_internal_pages_dirtied +=
      WT_STAT_DSRC_READ(from, cursor_truncate_internal_pages_dirtied);
    to->cursor_remove += WT_STAT_DSRC_READ(from, cursor_remove);
    to->cursor_remove_bytes += WT_STAT_DSRC_READ(from, cursor_remove_bytes);
    to->cursor_reserve += WT_STAT_DSRC_READ(from, cursor_reserve);
    to->cursor_reset += WT_STAT_DSRC_READ(from, cursor_reset);
    to->cursor_search += WT_STAT_DSRC_READ(from, cursor_search);
    to->cursor_search_hs += WT_STAT_DSRC_READ(from, cursor_search_hs);
    to->cursor_search_near += WT_STAT_DSRC_READ(from, cursor_search_near);
    to->cursor_truncate += WT_STAT_DSRC_READ(from, cursor_truncate);
    to->cursor_update += WT_STAT_DSRC_READ(from, cursor_update);
    to->cursor_update_bytes += WT_STAT_DSRC_READ(from, cursor_update_bytes);
    to->cursor_update_bytes_changed += WT_STAT_DSRC_READ(from, cursor_update_bytes_changed);
    to->cursor_write_exceeds_disagg_page_limit +=
      WT_STAT_DSRC_READ(from, cursor_write_exceeds_disagg_page_limit);
    to->layered_curs_insert += WT_STAT_DSRC_READ(from, layered_curs_insert);
    to->layered_curs_modify += WT_STAT_DSRC_READ(from, layered_curs_modify);
    to->layered_curs_next += WT_STAT_DSRC_READ(from, layered_curs_next);
    to->layered_curs_next_ingest += WT_STAT_DSRC_READ(from, layered_curs_next_ingest);
    to->layered_curs_next_stable += WT_STAT_DSRC_READ(from, layered_curs_next_stable);
    to->layered_curs_open_stable += WT_STAT_DSRC_READ(from, layered_curs_open_stable);
    to->layered_curs_prev += WT_STAT_DSRC_READ(from, layered_curs_prev);
    to->layered_curs_prev_ingest += WT_STAT_DSRC_READ(from, layered_curs_prev_ingest);
    to->layered_curs_prev_stable += WT_STAT_DSRC_READ(from, layered_curs_prev_stable);
    to->layered_curs_remove += WT_STAT_DSRC_READ(from, layered_curs_remove);
    to->layered_curs_reopen_stable += WT_STAT_DSRC_READ(from, layered_curs_reopen_stable);
    to->layered_curs_search_near += WT_STAT_DSRC_READ(from, layered_curs_search_near);
    to->layered_curs_search_near_ingest += WT_STAT_DSRC_READ(from, layered_curs_search_near_ingest);
    to->layered_curs_search_near_stable += WT_STAT_DSRC_READ(from, layered_curs_search_near_stable);
    to->layered_curs_search += WT_STAT_DSRC_READ(from, layered_curs_search);
    to->layered_curs_search_ingest += WT_STAT_DSRC_READ(from, layered_curs_search_ingest);
    to->layered_curs_search_stable += WT_STAT_DSRC_READ(from, layered_curs_search_stable);
    to->layered_curs_open_stable_ckpt_pickup_race +=
      WT_STAT_DSRC_READ(from, layered_curs_open_stable_ckpt_pickup_race);
    to->layered_curs_open_stable_refused +=
      WT_STAT_DSRC_READ(from, layered_curs_open_stable_refused);
    to->layered_curs_open_stable_stepdown_race +=
      WT_STAT_DSRC_READ(from, layered_curs_open_stable_stepdown_race);
    to->layered_curs_update += WT_STAT_DSRC_READ(from, layered_curs_update);
    to->layered_curs_restore_walk += WT_STAT_DSRC_READ(from, layered_curs_restore_walk);
    to->layered_stable_live_open_refused +=
      WT_STAT_DSRC_READ(from, layered_stable_live_open_refused);
    to->layered_curs_stable_value_tombstone_prefix +=
      WT_STAT_DSRC_READ(from, layered_curs_stable_value_tombstone_prefix);
    to->layered_curs_stable_value_tombstone_suffix +=
      WT_STAT_DSRC_READ(from, layered_curs_stable_value_tombstone_suffix);
    to->layered_curs_stable_value_tombstone +=
      WT_STAT_DSRC_READ(from, layered_curs_stable_value_tombstone);
    to->layered_curs_stable_value_tombstone_x3 +=
      WT_STAT_DSRC_READ(from, layered_curs_stable_value_tombstone_x3);
    to->layered_table_manager_checkpoints +=
      WT_STAT_DSRC_READ(from, layered_table_manager_checkpoints);
    to->layered_curs_blind_remove_follower +=
      WT_STAT_DSRC_READ(from, layered_curs_blind_remove_follower);
    to->layered_curs_blind_remove_ingest_deleted +=
      WT_STAT_DSRC_READ(from, layered_curs_blind_remove_ingest_deleted);
    to->layered_table_manager_checkpoints_disagg_pick_up_failed +=
      WT_STAT_DSRC_READ(from, layered_table_manager_checkpoints_disagg_pick_up_failed);
    to->layered_table_manager_checkpoints_disagg_pick_up_succeed +=
      WT_STAT_DSRC_READ(from, layered_table_manager_checkpoints_disagg_pick_up_succeed);
    to->layered_truncate_ingest_tombstones_written +=
      WT_STAT_DSRC_READ(from, layered_truncate_ingest_tombstones_written);
    to->layered_table_manager_logops_applied +=
      WT_STAT_DSRC_READ(from, layered_table_manager_logops_applied);
    to->layered_table_manager_logops_skipped +=
      WT_STAT_DSRC_READ(from, layered_table_manager_logops_skipped);
    to->layered_table_manager_skip_lsn += WT_STAT_DSRC_READ(from, layered_table_manager_skip_lsn);
    to->layered_truncate_list_search_calls +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_search_calls);
    to->layered_truncate_list_gc_runs += WT_STAT_DSRC_READ(from, layered_truncate_list_gc_runs);
    to->layered_truncate_list_gc_entries_removed +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_gc_entries_removed);
    to->layered_truncate_list_search_entries_walked +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_search_entries_walked);
    to->layered_truncate_list_gc_entries_examined +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_gc_entries_examined);
    to->layered_truncate_list_entries_inserted +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_entries_inserted);
    to->layered_truncate_list_clear_entries_removed +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_clear_entries_removed);
    to->layered_truncate_list_rollback_entries_removed +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_rollback_entries_removed);
    to->layered_truncate_list_search_hits +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_search_hits);
    to->layered_truncate_list_search_misses +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_search_misses);
    to->layered_truncate_list_write_conflicts +=
      WT_STAT_DSRC_READ(from, layered_truncate_list_write_conflicts);
    to->rec_vlcs_emptied_pages += WT_STAT_DSRC_READ(from, rec_vlcs_emptied_pages);
    to->rec_time_window_bytes_ts += WT_STAT_DSRC_READ(from, rec_time_window_bytes_ts);
    to->rec_time_window_bytes_txn += WT_STAT_DSRC_READ(from, rec_time_window_bytes_txn);
    to->rec_average_internal_page_delta_chain_length +=
      WT_STAT_DSRC_READ(from, rec_average_internal_page_delta_chain_length);
    to->rec_average_leaf_page_delta_chain_length +=
      WT_STAT_DSRC_READ(from, rec_average_leaf_page_delta_chain_length);
    to->rec_page_mods_le5 += WT_STAT_DSRC_READ(from, rec_page_mods_le5);
    to->rec_page_mods_le10 += WT_STAT_DSRC_READ(from, rec_page_mods_le10);
    to->rec_page_mods_le20 += WT_STAT_DSRC_READ(from, rec_page_mods_le20);
    to->rec_page_mods_le50 += WT_STAT_DSRC_READ(from, rec_page_mods_le50);
    to->rec_page_mods_le100 += WT_STAT_DSRC_READ(from, rec_page_mods_le100);
    to->rec_page_mods_le200 += WT_STAT_DSRC_READ(from, rec_page_mods_le200);
    to->rec_page_mods_le500 += WT_STAT_DSRC_READ(from, rec_page_mods_le500);
    to->rec_page_mods_gt500 += WT_STAT_DSRC_READ(from, rec_page_mods_gt500);
    to->rec_hs_wrapup_next_prev_calls += WT_STAT_DSRC_READ(from, rec_hs_wrapup_next_prev_calls);
    to->rec_deleted_ref_discarded += WT_STAT_DSRC_READ(from, rec_deleted_ref_discarded);
    to->rec_dictionary += WT_STAT_DSRC_READ(from, rec_dictionary);
    to->rec_free_page_id_due_to_failed_replacement_reconciliation +=
      WT_STAT_DSRC_READ(from, rec_free_page_id_due_to_failed_replacement_reconciliation);
    to->rec_page_full_image_internal += WT_STAT_DSRC_READ(from, rec_page_full_image_internal);
    to->rec_page_full_image_shared_hs_internal +=
      WT_STAT_DSRC_READ(from, rec_page_full_image_shared_hs_internal);
    to->rec_page_full_image_leaf += WT_STAT_DSRC_READ(from, rec_page_full_image_leaf);
    to->rec_page_full_image_shared_hs_leaf +=
      WT_STAT_DSRC_READ(from, rec_page_full_image_shared_hs_leaf);
    to->rec_ingest_keep_prepare_rollback +=
      WT_STAT_DSRC_READ(from, rec_ingest_keep_prepare_rollback);
    to->rec_page_delta_internal_key_deleted +=
      WT_STAT_DSRC_READ(from, rec_page_delta_internal_key_deleted);
    to->rec_page_delta_internal_key_updated +=
      WT_STAT_DSRC_READ(from, rec_page_delta_internal_key_updated);
    to->rec_page_delta_internal += WT_STAT_DSRC_READ(from, rec_page_delta_internal);
    to->rec_page_delta_shared_hs_internal +=
      WT_STAT_DSRC_READ(from, rec_page_delta_shared_hs_internal);
    to->rec_suffix_compression += WT_STAT_DSRC_READ(from, rec_suffix_compression);
    to->rec_multiblock_internal += WT_STAT_DSRC_READ(from, rec_multiblock_internal);
    to->rec_prefix_compression_delta += WT_STAT_DSRC_READ(from, rec_prefix_compression_delta);
    to->rec_prefix_compression_full += WT_STAT_DSRC_READ(from, rec_prefix_compression_full);
    to->rec_page_delta_leaf += WT_STAT_DSRC_READ(from, rec_page_delta_leaf);
    to->rec_page_delta_shared_hs_leaf += WT_STAT_DSRC_READ(from, rec_page_delta_shared_hs_leaf);
    to->rec_multiblock_leaf += WT_STAT_DSRC_READ(from, rec_multiblock_leaf);
    to->rec_overflow_key_leaf += WT_STAT_DSRC_READ(from, rec_overflow_key_leaf);
    to->rec_max_internal_page_deltas += WT_STAT_DSRC_READ(from, rec_max_internal_page_deltas);
    to->rec_max_leaf_page_deltas += WT_STAT_DSRC_READ(from, rec_max_leaf_page_deltas);
    if ((v = WT_STAT_DSRC_READ(from, rec_multiblock_max)) > to->rec_multiblock_max)
        to->rec_multiblock_max = v;
    to->rec_ingest_garbage_collection_keys_disk_image +=
      WT_STAT_DSRC_READ(from, rec_ingest_garbage_collection_keys_disk_image);
    to->rec_ingest_garbage_collection_keys_update_chain +=
      WT_STAT_DSRC_READ(from, rec_ingest_garbage_collection_keys_update_chain);
    to->rec_overflow_value += WT_STAT_DSRC_READ(from, rec_overflow_value);
    to->rec_page_delta_rejected_chain_size +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_chain_size);
    to->rec_page_delta_rejected_invalid_page_id +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_invalid_page_id);
    to->rec_page_delta_rejected_max_consecutive_exceeded +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_max_consecutive_exceeded);
    to->rec_page_delta_rejected_multiblock +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_multiblock);
    to->rec_page_delta_rejected_non_single_page +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_non_single_page);
    to->rec_page_delta_rejected_size_threshold +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_size_threshold);
    to->rec_page_delta_rejected_delete_threshold +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_delete_threshold);
    to->rec_page_delta_rejected_zero_entries +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_zero_entries);
    to->rec_page_delta_rejected_build_failed +=
      WT_STAT_DSRC_READ(from, rec_page_delta_rejected_build_failed);
    to->rec_pages += WT_STAT_DSRC_READ(from, rec_pages);
    to->rec_pages_eviction += WT_STAT_DSRC_READ(from, rec_pages_eviction);
    to->rec_pages_size_1MB_to_10MB += WT_STAT_DSRC_READ(from, rec_pages_size_1MB_to_10MB);
    to->rec_pages_size_10MB_to_100MB += WT_STAT_DSRC_READ(from, rec_pages_size_10MB_to_100MB);
    to->rec_pages_size_100MB_to_1GB += WT_STAT_DSRC_READ(from, rec_pages_size_100MB_to_1GB);
    to->rec_pages_size_1GB_plus += WT_STAT_DSRC_READ(from, rec_pages_size_1GB_plus);
    to->rec_page_delete += WT_STAT_DSRC_READ(from, rec_page_delete);
    to->rec_page_delta_eligible += WT_STAT_DSRC_READ(from, rec_page_delta_eligible);
    to->rec_time_aggr_newest_start_durable_ts +=
      WT_STAT_DSRC_READ(from, rec_time_aggr_newest_start_durable_ts);
    to->rec_time_aggr_newest_stop_durable_ts +=
      WT_STAT_DSRC_READ(from, rec_time_aggr_newest_stop_durable_ts);
    to->rec_time_aggr_newest_stop_ts += WT_STAT_DSRC_READ(from, rec_time_aggr_newest_stop_ts);
    to->rec_time_aggr_newest_stop_txn += WT_STAT_DSRC_READ(from, rec_time_aggr_newest_stop_txn);
    to->rec_time_aggr_newest_txn += WT_STAT_DSRC_READ(from, rec_time_aggr_newest_txn);
    to->rec_time_aggr_oldest_start_ts += WT_STAT_DSRC_READ(from, rec_time_aggr_oldest_start_ts);
    to->rec_time_aggr_prepared += WT_STAT_DSRC_READ(from, rec_time_aggr_prepared);
    to->rec_time_window_pages_prepared += WT_STAT_DSRC_READ(from, rec_time_window_pages_prepared);
    to->rec_time_window_pages_durable_start_ts +=
      WT_STAT_DSRC_READ(from, rec_time_window_pages_durable_start_ts);
    to->rec_time_window_pages_start_ts += WT_STAT_DSRC_READ(from, rec_time_window_pages_start_ts);
    to->rec_time_window_pages_start_txn += WT_STAT_DSRC_READ(from, rec_time_window_pages_start_txn);
    to->rec_time_window_pages_durable_stop_ts +=
      WT_STAT_DSRC_READ(from, rec_time_window_pages_durable_stop_ts);
    to->rec_time_window_pages_stop_ts += WT_STAT_DSRC_READ(from, rec_time_window_pages_stop_ts);
    to->rec_time_window_pages_stop_txn += WT_STAT_DSRC_READ(from, rec_time_window_pages_stop_txn);
    to->rec_pages_with_internal_deltas += WT_STAT_DSRC_READ(from, rec_pages_with_internal_deltas);
    to->rec_pages_with_leaf_deltas += WT_STAT_DSRC_READ(from, rec_pages_with_leaf_deltas);
    to->rec_time_window_prepared += WT_STAT_DSRC_READ(from, rec_time_window_prepared);
    to->rec_time_window_durable_start_ts +=
      WT_STAT_DSRC_READ(from, rec_time_window_durable_start_ts);
    to->rec_time_window_start_ts += WT_STAT_DSRC_READ(from, rec_time_window_start_ts);
    to->rec_time_window_start_txn += WT_STAT_DSRC_READ(from, rec_time_window_start_txn);
    to->rec_time_window_durable_stop_ts += WT_STAT_DSRC_READ(from, rec_time_window_durable_stop_ts);
    to->rec_time_window_stop_ts += WT_STAT_DSRC_READ(from, rec_time_window_stop_ts);
    to->rec_time_window_stop_txn += WT_STAT_DSRC_READ(from, rec_time_window_stop_txn);
    to->rec_skip_write += WT_STAT_DSRC_READ(from, rec_skip_write);
    to->session_compact += WT_STAT_DSRC_READ(from, session_compact);
    to->txn_read_race_prepare_commit += WT_STAT_DSRC_READ(from, txn_read_race_prepare_commit);
    to->txn_read_overflow_remove += WT_STAT_DSRC_READ(from, txn_read_overflow_remove);
    to->txn_read_race_prepare_update += WT_STAT_DSRC_READ(from, txn_read_race_prepare_update);
    to->txn_rts_btrees_applied += WT_STAT_DSRC_READ(from, txn_rts_btrees_applied);
    to->txn_rts_sweep_hs_keys_dryrun += WT_STAT_DSRC_READ(from, txn_rts_sweep_hs_keys_dryrun);
    to->txn_rts_hs_stop_older_than_newer_start +=
      WT_STAT_DSRC_READ(from, txn_rts_hs_stop_older_than_newer_start);
    to->txn_rts_inconsistent_ckpt += WT_STAT_DSRC_READ(from, txn_rts_inconsistent_ckpt);
    to->txn_rts_keys_removed += WT_STAT_DSRC_READ(from, txn_rts_keys_removed);
    to->txn_rts_keys_restored += WT_STAT_DSRC_READ(from, txn_rts_keys_restored);
    to->txn_rts_keys_removed_dryrun += WT_STAT_DSRC_READ(from, txn_rts_keys_removed_dryrun);
    to->txn_rts_keys_restored_dryrun += WT_STAT_DSRC_READ(from, txn_rts_keys_restored_dryrun);
    to->txn_rts_prepared_fast_truncate_dryrun +=
      WT_STAT_DSRC_READ(from, txn_rts_prepared_fast_truncate_dryrun);
    to->txn_rts_hs_restore_tombstones += WT_STAT_DSRC_READ(from, txn_rts_hs_restore_tombstones);
    to->txn_rts_hs_restore_updates += WT_STAT_DSRC_READ(from, txn_rts_hs_restore_updates);
    to->txn_rts_prepared_fast_truncate += WT_STAT_DSRC_READ(from, txn_rts_prepared_fast_truncate);
    to->txn_rts_btrees_skipped += WT_STAT_DSRC_READ(from, txn_rts_btrees_skipped);
    to->txn_rts_delete_rle_skipped += WT_STAT_DSRC_READ(from, txn_rts_delete_rle_skipped);
    to->txn_rts_stable_rle_skipped += WT_STAT_DSRC_READ(from, txn_rts_stable_rle_skipped);
    to->txn_rts_sweep_hs_keys += WT_STAT_DSRC_READ(from, txn_rts_sweep_hs_keys);
    to->txn_rts_hs_restore_tombstones_dryrun +=
      WT_STAT_DSRC_READ(from, txn_rts_hs_restore_tombstones_dryrun);
    to->txn_rts_hs_restore_updates_dryrun +=
      WT_STAT_DSRC_READ(from, txn_rts_hs_restore_updates_dryrun);
    to->txn_rts_hs_removed += WT_STAT_DSRC_READ(from, txn_rts_hs_removed);
    to->txn_rts_hs_removed_dryrun += WT_STAT_DSRC_READ(from, txn_rts_hs_removed_dryrun);
    to->txn_update_conflict += WT_STAT_DSRC_READ(from, txn_update_conflict);
}

static const char *const __stats_connection_desc[] = {
  "autocommit: retries for readonly operations",
  "autocommit: retries for update operations",
  "background-compact: background compact failed calls",
  "background-compact: background compact failed calls due to cache pressure",
  "background-compact: background compact interrupted",
  "background-compact: background compact moving average of bytes rewritten",
  "background-compact: background compact recovered bytes",
  "background-compact: background compact running",
  "background-compact: background compact skipped file, it is part of the exclude list",
  "background-compact: background compact skipped file, it is smaller than 1MB in size",
  "background-compact: background compact skipped file, not meeting requirements for compaction",
  "background-compact: background compact skipped, last compact was unsuccessful/less successful "
  "than average",
  "background-compact: background compact skipped, no such file exists",
  "background-compact: background compact skipped, there is a permissions issue",
  "background-compact: background compact sleeps due to cache pressure",
  "background-compact: background compact successful calls",
  "background-compact: background compact timeout",
  "background-compact: number of files tracked by background compaction",
  "backup: backup cursor open",
  "backup: backup duplicate cursor open",
  "backup: backup granularity size",
  "backup: backup total bits cleared",
  "backup: incremental backup enabled",
  "backup: opening the backup cursor in progress",
  "backup: total modified incremental blocks",
  "backup: total modified incremental blocks with compressed data",
  "backup: total modified incremental blocks without compressed data",
  "block-disagg: Bytes read from the shared history store in SLS",
  "block-disagg: Bytes written to the shared history store in SLS",
  "block-disagg: Disaggregated block manager get",
  "block-disagg: Disaggregated block manager get cold page",
  "block-disagg: Disaggregated block manager get from the shared history store in SLS",
  "block-disagg: Disaggregated block manager log handle put failure",
  "block-disagg: Disaggregated block manager page discard calls",
  "block-disagg: Disaggregated block manager put",
  "block-disagg: Disaggregated block manager put cold page",
  "block-disagg: Disaggregated block manager put to the shared history store in SLS",
  "block-disagg: Disaggregated block manager read ahead of materialization frontier",
  "block-manager: blocks pre-loaded",
  "block-manager: blocks read",
  "block-manager: blocks written",
  "block-manager: bytes read",
  "block-manager: bytes read for internal pages",
  "block-manager: bytes read for internal pages before decompression and decryption",
  "block-manager: bytes read for leaf pages",
  "block-manager: bytes read for leaf pages before decompression and decryption",
  "block-manager: bytes read via memory map API",
  "block-manager: bytes read via system call API",
  "block-manager: bytes saved from being written when using internal page deltas",
  "block-manager: bytes saved from being written when using leaf page deltas",
  "block-manager: bytes written",
  "block-manager: bytes written by compaction",
  "block-manager: bytes written for checkpoint",
  "block-manager: bytes written for internal pages after compression and encryption",
  "block-manager: bytes written for internal pages before compression and encryption",
  "block-manager: bytes written for leaf pages after compression and encryption",
  "block-manager: bytes written for leaf pages before compression and encryption",
  "block-manager: bytes written via memory map API",
  "block-manager: bytes written via system call API",
  "block-manager: first-fit allocation searches",
  "block-manager: first-fit allocation size buckets scanned",
  "block-manager: mapped blocks read",
  "block-manager: mapped bytes read",
  "block-manager: number of internal page deltas written that were between 0-20 percent the size "
  "of the full image",
  "block-manager: number of internal page deltas written that were between 20-40 percent the size "
  "of the full image",
  "block-manager: number of internal page deltas written that were between 40-60 percent the size "
  "of the full image",
  "block-manager: number of internal page deltas written that were between 60-80 percent the size "
  "of the full image",
  "block-manager: number of internal page deltas written that were between 80-100 percent the size "
  "of the full image",
  "block-manager: number of internal page deltas written that were greater than the size of the "
  "full image",
  "block-manager: number of leaf page deltas written that were between 0-20 percent the size of "
  "the full image",
  "block-manager: number of leaf page deltas written that were between 20-40 percent the size of "
  "the full image",
  "block-manager: number of leaf page deltas written that were between 40-60 percent the size of "
  "the full image",
  "block-manager: number of leaf page deltas written that were between 60-80 percent the size of "
  "the full image",
  "block-manager: number of leaf page deltas written that were between 80-100 percent the size of "
  "the full image",
  "block-manager: number of leaf page deltas written that were greater than the size of the full "
  "image",
  "block-manager: number of times the file was remapped because it changed size via fallocate or "
  "truncate",
  "block-manager: number of times the region was remapped via write",
  "block-manager: time spent(usecs) on the most recent search of available extents during "
  "first-fit allocation",
  "cache: application eviction assists stopped when the bounded wait was exhausted",
  "cache: application requested eviction interrupt",
  "cache: application requested page acquisition interruption",
  "cache: application thread time evicting (usecs)",
  "cache: application threads eviction requested with cache fill ratio < 25%",
  "cache: application threads eviction requested with cache fill ratio >= 25% and < 50%",
  "cache: application threads eviction requested with cache fill ratio >= 50% and < 75%",
  "cache: application threads eviction requested with cache fill ratio >= 75%",
  "cache: application threads eviction skip page with updates or dirty page",
  "cache: application threads page read from disk to cache count",
  "cache: application threads page read from disk to cache time (usecs)",
  "cache: application threads page write from cache to disk count",
  "cache: application threads page write from cache to disk time (usecs)",
  "cache: bytes allocated for updates",
  "cache: bytes allocated for updates from the ingest btrees",
  "cache: bytes allocated for updates from the stable btrees",
  "cache: bytes belonging to page images in the cache",
  "cache: bytes belonging to page images in the cache from the ingest btrees",
  "cache: bytes belonging to page images in the cache from the stable btrees",
  "cache: bytes belonging to the history store table in the cache",
  "cache: bytes currently in the cache",
  "cache: bytes dirty in the cache cumulative",
  "cache: bytes not belonging to page images in the cache",
  "cache: bytes of clean re-instantiation images retained by checkpoint scrub",
  "cache: bytes read into cache",
  "cache: bytes released by trimming page read buffers",
  "cache: bytes written from cache",
  "cache: cache tolerance configured",
  "cache: checkpoint blocked page eviction",
  "cache: checkpoint of history store file blocked non-history store page eviction",
  "cache: checkpoint scrub skipped because the page will be left dirty",
  "cache: dirty bytes belonging to the history store table in the cache",
  "cache: dirty internal page cannot be evicted in disaggregated storage",
  "cache: disaggregated tables the eviction server published",
  "cache: evict page attempts by eviction server",
  "cache: evict page attempts by eviction worker threads",
  "cache: evict page failures by eviction server",
  "cache: evict page failures by eviction worker threads",
  "cache: eviction calls to get a page found queue empty",
  "cache: eviction calls to get a page found queue empty after locking",
  "cache: eviction currently operating in aggressive mode",
  "cache: eviction empty score",
  "cache: eviction gave up due to detecting a disk value without a timestamp behind the last "
  "update on the chain",
  "cache: eviction gave up due to detecting a tombstone without a timestamp ahead of the selected "
  "on disk update",
  "cache: eviction gave up due to detecting a tombstone without a timestamp ahead of the selected "
  "on disk update after validating the update chain",
  "cache: eviction gave up due to detecting update chain entries without timestamps after the "
  "selected on disk update",
  "cache: eviction gave up due to needing to remove a record from the history store but checkpoint "
  "is running",
  "cache: eviction gave up due to no progress being made",
  "cache: eviction passes of a file",
  "cache: eviction server candidate queue empty when topping up",
  "cache: eviction server candidate queue not empty when topping up",
  "cache: eviction server completed walks of all dhandles",
  "cache: eviction server push pages to queue failed because of racing with setting flag",
  "cache: eviction server queued pages with updates above the checkpoint timestamp for the running "
  "checkpoint to adopt",
  "cache: eviction server refills that ended after visiting every handle",
  "cache: eviction server refills that ended because a handle operation interrupted the walk",
  "cache: eviction server refills that ended for shutdown or cache pool reconfiguration",
  "cache: eviction server refills that ended with the queue filled",
  "cache: eviction server skipped the internal pages if eviction is not in aggressive mode",
  "cache: eviction server skipped the pages already in the urgent queue",
  "cache: eviction server skipped the pages when prefetching",
  "cache: eviction server skipped the root pages",
  "cache: eviction server skips btrees that are read-only when looking only for dirty or update "
  "pages and the btree holds none",
  "cache: eviction server skips clean history store pages with updates when a precise checkpoint "
  "is in progress",
  "cache: eviction server skips dirty pages during a running checkpoint",
  "cache: eviction server skips disaggregated trees already visited by the ongoing checkpoint",
  "cache: eviction server skips ingest btrees in disagg",
  "cache: eviction server skips internal pages as it has an active child",
  "cache: eviction server skips metadata pages with history",
  "cache: eviction server skips pages on an outdated disaggregated read-only btree that a reader "
  "still has open",
  "cache: eviction server skips pages that are written with transactions greater than the "
  "checkpoint timestamp",
  "cache: eviction server skips pages that are written with transactions greater than the last "
  "running",
  "cache: eviction server skips pages that are written with transactions greater than the prune "
  "timestamp",
  "cache: eviction server skips pages that have been reconciled previously at the same prune "
  "timestamp",
  "cache: eviction server skips pages that previously failed eviction and likely will again",
  "cache: eviction server skips pages that we do not want to evict",
  "cache: eviction server skips restored pages whose pinned stable timestamp and oldest "
  "transaction ID have not moved since the last eviction",
  "cache: eviction server skips resuming trees whose walk already traversed the whole tree",
  "cache: eviction server skips stable btrees in disagg",
  "cache: eviction server skips tree that we do not want to evict",
  "cache: eviction server skips tree that we do not want to evict before releasing the handle list "
  "lock",
  "cache: eviction server skips trees because there are too many active walks",
  "cache: eviction server skips trees that are being checkpointed",
  "cache: eviction server skips trees that are configured to stick in cache",
  "cache: eviction server skips trees that disable eviction",
  "cache: eviction server skips trees that were not useful before",
  "cache: eviction server slept, because we did not make progress with eviction",
  "cache: eviction server time in eviction passes, including backoff waits and server-driven "
  "eviction (usecs)",
  "cache: eviction server time refilling eviction queues (usecs)",
  "cache: eviction server time sleeping because eviction made no progress (usecs)",
  "cache: eviction server time updating the pinned timestamp and oldest transaction ID (usecs)",
  "cache: eviction server time waiting for the handle list lock during queue refills (usecs)",
  "cache: eviction server time walking trees during queue refills (usecs)",
  "cache: eviction server unable to reach eviction goal",
  "cache: eviction server waiting for a leaf page",
  "cache: eviction server walks trees that queue no pages for a one-page target",
  "cache: eviction server walks trees within their walk period because they dominate the cache",
  "cache: eviction server walks trees within their walk period because they dominate the cache but "
  "queues no pages",
  "cache: eviction state",
  "cache: eviction threshold cache full target multiplied by 100 for precision",
  "cache: eviction threshold cache full trigger multiplied by 100 for precision",
  "cache: eviction threshold dirty target multiplied by 100 for precision",
  "cache: eviction threshold dirty trigger multiplied by 100 for precision",
  "cache: eviction threshold updates target multiplied by 100 for precision",
  "cache: eviction threshold updates trigger multiplied by 100 for precision",
  "cache: eviction walk most recent sleeps for checkpoint handle gathering",
  "cache: eviction walk pages queued that had updates",
  "cache: eviction walk pages queued that were clean",
  "cache: eviction walk pages queued that were dirty",
  "cache: eviction walk pages seen that had updates",
  "cache: eviction walk pages seen that were clean",
  "cache: eviction walk pages seen that were dirty",
  "cache: eviction walk restored - had to walk this many pages",
  "cache: eviction walk restored position",
  "cache: eviction walk restored position differs from the saved one",
  "cache: eviction walk target pages histogram - 0-9",
  "cache: eviction walk target pages histogram - 10-31",
  "cache: eviction walk target pages histogram - 128 and higher",
  "cache: eviction walk target pages histogram - 32-63",
  "cache: eviction walk target pages histogram - 64-128",
  "cache: eviction walk target pages reduced due to history store cache pressure",
  "cache: eviction walk target strategy clean pages",
  "cache: eviction walk target strategy dirty pages",
  "cache: eviction walk target strategy pages with updates",
  "cache: eviction walks abandoned",
  "cache: eviction walks gave up because they restarted their walk twice",
  "cache: eviction walks gave up because they saw too many pages and found no candidates",
  "cache: eviction walks gave up because they saw too many pages and found too few candidates",
  "cache: eviction walks random search fails to locate a page, results in a null position",
  "cache: eviction walks reached end of tree",
  "cache: eviction walks restarted",
  "cache: eviction walks started from root of tree",
  "cache: eviction walks started from saved location in tree",
  "cache: eviction worker thread active",
  "cache: eviction worker thread stable number",
  "cache: evictions that found no snapshot published by the running checkpoint",
  "cache: files with active eviction walks",
  "cache: files with new eviction walks started",
  "cache: forced eviction - do not retry count to evict pages selected to evict during "
  "reconciliation",
  "cache: forced eviction - history store pages failed to evict while session has history store "
  "cursor open",
  "cache: forced eviction - history store pages selected while session has history store cursor "
  "open",
  "cache: forced eviction - history store pages successfully evicted while session has history "
  "store cursor open",
  "cache: forced eviction - pages evicted belonging to ingest btrees count",
  "cache: forced eviction - pages evicted that were clean count",
  "cache: forced eviction - pages evicted that were dirty count",
  "cache: forced eviction - pages selected because of a large number of updates to a single item",
  "cache: forced eviction - pages selected because of too many deleted items count",
  "cache: forced eviction - pages selected belonging to ingest btrees unable to be evicted count",
  "cache: forced eviction - pages selected count",
  "cache: forced eviction - pages selected unable to be evicted count",
  "cache: garbage collection from the ingest btree page is skipped because the prune timestamp has "
  "not moved",
  "cache: hazard pointer blocked page eviction",
  "cache: hazard pointer check calls",
  "cache: hazard pointer check entries walked",
  "cache: hazard pointer maximum array length",
  "cache: history store cursor not cached during eviction",
  "cache: history store table insert calls",
  "cache: history store table insert calls that returned restart",
  "cache: history store table key to be processed",
  "cache: history store table max on-disk size",
  "cache: history store table on-disk size",
  "cache: history store table reads",
  "cache: history store table reads missed",
  "cache: history store table reads requiring squashed modifies",
  "cache: history store table resolved updates without timestamps that lose their durable "
  "timestamp",
  "cache: history store table truncation by rollback to stable to remove an unstable update",
  "cache: history store table truncation by rollback to stable to remove an update",
  "cache: history store table truncation to remove all the keys of a btree",
  "cache: history store table truncation to remove an update",
  "cache: history store table truncation to remove range of updates due to an update without a "
  "timestamp on data page",
  "cache: history store table truncation to remove range of updates due to key being removed from "
  "the data page during reconciliation",
  "cache: history store table truncations that would have happened in non-dryrun mode",
  "cache: history store table truncations to remove an unstable update that would have happened in "
  "non-dryrun mode",
  "cache: history store table truncations to remove an update that would have happened in "
  "non-dryrun mode",
  "cache: history store table update to be processed",
  "cache: history store table updates without timestamps fixed up by reinserting with the fixed "
  "timestamp",
  "cache: history store table writes requiring squashed modifies",
  "cache: in-memory page passed criteria to be split",
  "cache: in-memory page splits",
  "cache: in-memory page splits performed on ingest btree pages",
  "cache: ingest pages evicted",
  "cache: internal page split blocked its eviction",
  "cache: internal pages evicted",
  "cache: internal pages queued for eviction",
  "cache: internal pages read into cache",
  "cache: internal pages seen by eviction walk",
  "cache: internal pages seen by eviction walk that are already queued",
  "cache: internal pages split during eviction",
  "cache: leaf pages currently held in the cache",
  "cache: leaf pages read into cache",
  "cache: leaf pages split during eviction",
  "cache: locate a random in-mem ref by examining all entries on the root page",
  "cache: maximum bytes configured",
  "cache: maximum clean page size seen at eviction per checkpoint",
  "cache: maximum dirty page size seen at eviction per checkpoint",
  "cache: maximum gap between unvisited page and connection evict pass generation seen at eviction",
  "cache: maximum gap between unvisited page and connection evict pass generation seen at eviction "
  "per checkpoint",
  "cache: maximum gap between visited page and connection evict pass generation seen at eviction",
  "cache: maximum gap between visited page and connection evict pass generation seen at eviction "
  "per checkpoint",
  "cache: maximum milliseconds spent at a single eviction",
  "cache: maximum milliseconds spent at a single eviction per checkpoint",
  "cache: maximum number of times a page tried to be added to eviction queue but fail",
  "cache: maximum number of times a page tried to be evicted",
  "cache: maximum updates page size seen at eviction per checkpoint",
  "cache: modified page evict attempts by application threads",
  "cache: modified page evict failures by application threads",
  "cache: modified pages evicted",
  "cache: multi-block reconciliation blocked whilst checkpoint is running",
  "cache: npos read - had to walk this many pages",
  "cache: number of internal pages read that had deltas attached",
  "cache: number of leaf pages read that had deltas attached",
  "cache: number of times dirty trigger was reached",
  "cache: number of times eviction trigger was reached",
  "cache: number of times updates trigger was reached",
  "cache: number of times when cas update the btree max_lsn failed",
  "cache: obsolete updates removed",
  "cache: operations timed out waiting for space in cache",
  "cache: overflow keys on a multiblock row-store page blocked its eviction",
  "cache: overflow pages read into cache",
  "cache: page evict attempts by application threads",
  "cache: page evict failures by application threads",
  "cache: page eviction blocked due to materialization frontier",
  "cache: page eviction blocked in disaggregated storage as it can only be written by the next "
  "checkpoint",
  "cache: page split during eviction deepened the tree",
  "cache: page written requiring history store records",
  "cache: pages already in queue when topping up",
  "cache: pages considered for eviction that were brought in by pre-fetch",
  "cache: pages currently held in the cache",
  "cache: pages currently held in the cache from the ingest btrees",
  "cache: pages currently held in the cache from the stable btrees",
  "cache: pages dirtied by fast-truncate in uncommitted txn - bytes",
  "cache: pages dirtied due to obsolete time window by eviction",
  "cache: pages evicted ahead of the page materialization frontier",
  "cache: pages evicted in parallel with checkpoint",
  "cache: pages queued for eviction",
  "cache: pages queued for eviction post lru sorting",
  "cache: pages queued for urgent eviction",
  "cache: pages queued for urgent eviction during walk",
  "cache: pages queued for urgent eviction from history store due to high dirty content",
  "cache: pages read into cache",
  "cache: pages read into cache after truncate",
  "cache: pages read into cache after truncate in prepare state",
  "cache: pages read into cache by checkpoint",
  "cache: pages read into cache whose read buffer was trimmed to the page size",
  "cache: pages removed from the ordinary queue to be queued for urgent eviction",
  "cache: pages requested from the cache",
  "cache: pages requested from the cache due to pre-fetch",
  "cache: pages requested from the cache internal",
  "cache: pages requested from the cache leaf",
  "cache: pages requested from the history store",
  "cache: pages seen by eviction walk",
  "cache: pages seen by eviction walk that are already queued",
  "cache: pages selected for eviction unable to be evicted",
  "cache: pages selected for eviction unable to be evicted because of active children on an "
  "internal page",
  "cache: pages selected for eviction unable to be evicted because of failure in reconciliation",
  "cache: pages selected for eviction unable to be evicted because of race between checkpoint and "
  "updates without timestamps",
  "cache: pages selected for eviction unable to be evicted belonging to ingest btrees",
  "cache: pages walked for eviction",
  "cache: pages with a clean re-instantiation image retained by checkpoint scrub",
  "cache: pages with an unresolved multiblock split flagged by checkpoint to be evicted soon",
  "cache: pages with an unresolved multiblock split re-reconciled by checkpoint",
  "cache: pages written from cache",
  "cache: pages written requiring in-memory restoration due to checkpoint scrub",
  "cache: pages written requiring in-memory restoration due to invisible updates",
  "cache: pages written requiring in-memory restoration due to scrub eviction",
  "cache: percentage of cache held as dirty leaf bytes by the top 32 tables",
  "cache: percentage of cache held as dirty leaf bytes by the top 5 tables",
  "cache: percentage of cache held as update bytes by the top 32 tables",
  "cache: percentage of cache held as update bytes by the top 5 tables",
  "cache: percentage of cache held by the top 32 tables",
  "cache: percentage of cache held by the top 5 tables",
  "cache: percentage overhead",
  "cache: precise checkpoint caused an eviction to be skipped because any dirty content needs to "
  "remain in cache",
  "cache: realizing in-memory split after reconciliation failed due to internal lock busy",
  "cache: recent modification of a page blocked its eviction",
  "cache: reconciled pages scrubbed and added back to the cache clean",
  "cache: reverse splits performed",
  "cache: reverse splits skipped because of VLCS namespace gap restrictions",
  "cache: shared disk bucket lock contention count",
  "cache: shared disk bytes saved by sharing duplicate disk images",
  "cache: shared disk hash table size",
  "cache: shared disk hit",
  "cache: shared disk miss",
  "cache: shared history store cursor not cached during eviction",
  "cache: size of delta updates reconstructed on the base page",
  "cache: size of tombstones restored when reading a page",
  "cache: the number of times full update inserted to history store",
  "cache: the number of times reverse modify inserted to history store",
  "cache: threads waiting for candidates, summed over eviction server refills",
  "cache: time eviction worker threads spend waiting for locks (usecs)",
  "cache: total milliseconds spent inside reentrant history store evictions in a reconciliation",
  "cache: tracked bytes belonging to internal pages in the cache",
  "cache: tracked bytes belonging to internal pages in the cache from the ingest btrees",
  "cache: tracked bytes belonging to internal pages in the cache from the stable btrees",
  "cache: tracked bytes belonging to leaf pages in the cache",
  "cache: tracked bytes belonging to leaf pages in the cache from the ingest btrees",
  "cache: tracked bytes belonging to leaf pages in the cache from the stable btrees",
  "cache: tracked dirty bytes in the cache",
  "cache: tracked dirty bytes in the cache from the ingest btrees",
  "cache: tracked dirty bytes in the cache from the stable btrees",
  "cache: tracked dirty internal page bytes in the cache",
  "cache: tracked dirty internal page bytes in the cache from the ingest btrees",
  "cache: tracked dirty internal page bytes in the cache from the stable btrees",
  "cache: tracked dirty leaf page bytes in the cache",
  "cache: tracked dirty leaf page bytes in the cache from the ingest btrees",
  "cache: tracked dirty leaf page bytes in the cache from the stable btrees",
  "cache: tracked dirty pages in the cache",
  "cache: tracked dirty pages in the cache from the ingest btrees",
  "cache: tracked dirty pages in the cache from the stable btrees",
  "cache: trees with at least 16MB and less than 256MB of leaf pages in the cache, as of the last "
  "sweep",
  "cache: trees with at least 1MB and less than 16MB of leaf pages in the cache, as of the last "
  "sweep",
  "cache: trees with at least 256MB of leaf pages in the cache, as of the last sweep",
  "cache: trees with dirty leaf pages in the cache, as of the last sweep",
  "cache: trees with less than 1MB of leaf pages in the cache, as of the last sweep",
  "cache: trees with no leaf pages in the cache, as of the last sweep",
  "cache: uncommitted truncate blocked page eviction",
  "cache: unmodified pages evicted",
  "cache: update bytes belonging to the history store table in the cache",
  "cache: updates in uncommitted txn - bytes",
  "cache: updates in uncommitted txn - count",
  "capacity: background fsync file handles considered",
  "capacity: background fsync file handles synced",
  "capacity: background fsync time (msecs)",
  "capacity: bytes read",
  "capacity: bytes written for checkpoint",
  "capacity: bytes written for eviction",
  "capacity: bytes written for log",
  "capacity: bytes written total",
  "capacity: threshold to call fsync",
  "capacity: time waiting due to total capacity (usecs)",
  "capacity: time waiting during checkpoint (usecs)",
  "capacity: time waiting during eviction (usecs)",
  "capacity: time waiting during logging (usecs)",
  "capacity: time waiting during read (usecs)",
  "checkpoint-cleanup: checkpoint cleanup thread started",
  "checkpoint-cleanup: checkpoint cleanup thread stopped",
  "checkpoint-cleanup: internal pages whose deleted children were all still visible to some reader",
  "checkpoint-cleanup: most recent duration on all eligible files (usecs)",
  "checkpoint-cleanup: most recent handles processed",
  "checkpoint-cleanup: most recent in-memory pages visited",
  "checkpoint-cleanup: pages added for eviction",
  "checkpoint-cleanup: pages dirtied due to obsolete time window",
  "checkpoint-cleanup: pages read into cache (reclaim_space)",
  "checkpoint-cleanup: pages read into cache due to obsolete time window",
  "checkpoint-cleanup: pages removed",
  "checkpoint-cleanup: pages skipped during tree walk",
  "checkpoint-cleanup: pages visited",
  "checkpoint-cleanup: successful calls",
  "checkpoint: checkpoint has acquired a snapshot for its transaction",
  "checkpoint: checkpoints skipped because database was clean",
  "checkpoint: fsync calls after allocating the transaction ID",
  "checkpoint: fsync duration after allocating the transaction ID (usecs)",
  "checkpoint: generation",
  "checkpoint: max time (msecs)",
  "checkpoint: metadata operations applied during disaggregated checkpoint",
  "checkpoint: metadata operations skipped during disaggregated checkpoint because they were not "
  "stable",
  "checkpoint: min time (msecs)",
  "checkpoint: most recent duration for checkpoint dropping all handles (usecs)",
  "checkpoint: most recent duration for gathering all handles (usecs)",
  "checkpoint: most recent duration for gathering applied handles (usecs)",
  "checkpoint: most recent duration for gathering skipped handles (usecs)",
  "checkpoint: most recent duration for locking the handles (usecs)",
  "checkpoint: most recent handles applied",
  "checkpoint: most recent handles checkpoint dropped",
  "checkpoint: most recent handles metadata locked",
  "checkpoint: most recent handles skipped",
  "checkpoint: most recent handles walked",
  "checkpoint: most recent time (msecs)",
  "checkpoint: number of bytes reconciled",
  "checkpoint: number of checkpoints started by api",
  "checkpoint: number of checkpoints started by compaction",
  "checkpoint: number of files synced",
  "checkpoint: number of handles visited after writes complete",
  "checkpoint: number of history store pages reconciled",
  "checkpoint: number of history store pages skipped because they were first dirtied after the "
  "history store pass started",
  "checkpoint: number of internal pages visited",
  "checkpoint: number of leaf pages visited",
  "checkpoint: number of pages reconciled",
  "checkpoint: number of pages reconciled by checkpoint parallel worker threads",
  "checkpoint: number of pages whose reconciliation was skipped because eviction already "
  "reconciled them under the checkpoint snapshot",
  "checkpoint: prepare currently running",
  "checkpoint: prepare max time (msecs)",
  "checkpoint: prepare min time (msecs)",
  "checkpoint: prepare most recent time (msecs)",
  "checkpoint: prepare total time (msecs)",
  "checkpoint: progress state",
  "checkpoint: scrub dirty target",
  "checkpoint: scrub max time (msecs)",
  "checkpoint: scrub min time (msecs)",
  "checkpoint: scrub most recent time (msecs)",
  "checkpoint: scrub total time (msecs)",
  "checkpoint: shared metadata queue drain most recent time (msecs)",
  "checkpoint: step down checkpoint max time (msecs)",
  "checkpoint: step down checkpoint min time (msecs)",
  "checkpoint: step down checkpoint most recent time (msecs)",
  "checkpoint: step down checkpoint total time (msecs)",
  "checkpoint: stop timing stress active",
  "checkpoint: the percentage of checkpoint sync time spent in reconciliation across all threads",
  "checkpoint: time spent on per-tree checkpoint work (usecs)",
  "checkpoint: time the checkpoint thread spent waiting for parallel reconciliation workers "
  "(usecs)",
  "checkpoint: time the checkpoint thread spent walking trees during checkpoint (usecs)",
  "checkpoint: total failed number of checkpoints",
  "checkpoint: total succeed number of checkpoints",
  "checkpoint: total time (msecs)",
  "checkpoint: total time (msecs) writing pages to stable storage during checkpoint reconciliation",
  "checkpoint: wait cycles while cache dirty level is decreasing",
  "connection: auto adjusting condition resets",
  "connection: auto adjusting condition wait calls",
  "connection: auto adjusting condition wait raced to update timeout and skipped updating",
  "connection: btrees currently open",
  "connection: condition wakes done as individual signals",
  "connection: counted condition wakes that fell back to a broadcast",
  "connection: detected system time went backwards",
  "connection: files currently open",
  "connection: hash bucket array size for data handles",
  "connection: hash bucket array size general",
  "connection: memory allocations",
  "connection: memory frees",
  "connection: memory re-allocations",
  "connection: number of sessions without a sweep for 5+ minutes",
  "connection: number of sessions without a sweep for 60+ minutes",
  "connection: pthread mutex condition wait calls",
  "connection: pthread mutex shared lock read-lock calls",
  "connection: pthread mutex shared lock write-lock calls",
  "connection: total fsync I/Os",
  "connection: total read I/Os",
  "connection: total write I/Os",
  "cursor: Total number of deleted leaf pages skipped during tree walk",
  "cursor: Total number of entries skipped by cursor next calls",
  "cursor: Total number of entries skipped by cursor prev calls",
  "cursor: Total number of entries skipped to position the history store cursor",
  "cursor: Total number of in-memory deleted internal pages of a read-only btree skipped during "
  "tree walk",
  "cursor: Total number of in-memory deleted pages skipped during tree walk",
  "cursor: Total number of on-disk deleted internal pages skipped during tree walk",
  "cursor: Total number of on-disk deleted pages skipped during tree walk",
  "cursor: Total number of times a search near has exited due to prefix config",
  "cursor: Total number of times a tree walk waited for the page lock during the page skip check",
  "cursor: Total number of times cursor fails to temporarily release pinned page to encourage "
  "eviction of hot or large page",
  "cursor: Total number of times cursor temporarily releases pinned page to encourage eviction of "
  "hot or large page",
  "cursor: bulk cursor count",
  "cursor: cached cursor count",
  "cursor: cursor bound calls that return an error",
  "cursor: cursor bounds cleared from reset",
  "cursor: cursor bounds comparisons performed",
  "cursor: cursor bounds next called on an unpositioned cursor",
  "cursor: cursor bounds next early exit",
  "cursor: cursor bounds prev called on an unpositioned cursor",
  "cursor: cursor bounds prev early exit",
  "cursor: cursor bounds search early exit",
  "cursor: cursor bounds search near call repositioned cursor",
  "cursor: cursor bulk loaded cursor insert calls",
  "cursor: cursor cache calls that return an error",
  "cursor: cursor close calls that result in cache",
  "cursor: cursor close calls that return an error",
  "cursor: cursor compare calls that return an error",
  "cursor: cursor create calls",
  "cursor: cursor equals calls that return an error",
  "cursor: cursor get key calls that return an error",
  "cursor: cursor get value calls that return an error",
  "cursor: cursor insert calls that return an error",
  "cursor: cursor insert key and value bytes",
  "cursor: cursor largest key calls that return an error",
  "cursor: cursor modify calls",
  "cursor: cursor modify calls that return an error",
  "cursor: cursor modify key and value bytes affected",
  "cursor: cursor modify value bytes modified",
  "cursor: cursor next calls",
  "cursor: cursor next calls that return an error",
  "cursor: cursor next calls that skip due to a globally visible history store tombstone",
  "cursor: cursor next calls that skip greater than 1 and fewer than 100 entries",
  "cursor: cursor next calls that skip greater than or equal to 100 entries",
  "cursor: cursor next random calls that return an error",
  "cursor: cursor next raw key value batch calls",
  "cursor: cursor next raw kv batch calls that return an error",
  "cursor: cursor operation restarted",
  "cursor: cursor prev calls",
  "cursor: cursor prev calls that return an error",
  "cursor: cursor prev calls that skip due to a globally visible history store tombstone",
  "cursor: cursor prev calls that skip greater than or equal to 100 entries",
  "cursor: cursor prev calls that skip less than 100 entries",
  "cursor: cursor reconfigure calls that return an error",
  "cursor: cursor remove calls",
  "cursor: cursor remove calls that return an error",
  "cursor: cursor remove key bytes removed",
  "cursor: cursor reopen calls that return an error",
  "cursor: cursor reserve calls",
  "cursor: cursor reserve calls that return an error",
  "cursor: cursor reset calls",
  "cursor: cursor reset calls that return an error",
  "cursor: cursor search calls",
  "cursor: cursor search calls that return an error",
  "cursor: cursor search history store calls",
  "cursor: cursor search near calls",
  "cursor: cursor search near calls that return an error",
  "cursor: cursor sweep buckets",
  "cursor: cursor sweep cursors closed",
  "cursor: cursor sweep cursors examined",
  "cursor: cursor sweeps",
  "cursor: cursor truncate calls",
  "cursor: cursor truncates performed on individual keys",
  "cursor: cursor update calls",
  "cursor: cursor update calls that return an error",
  "cursor: cursor update key and value bytes",
  "cursor: cursor update value size change",
  "cursor: cursor writes rejected for exceeding the maximum disaggregated page size",
  "cursor: cursors reused from cache",
  "cursor: insert calls",
  "cursor: number of memory allocations performed in service of cursor next raw key value batch",
  "cursor: number of results requested by callers of cursor next raw key value batch",
  "cursor: number of results returned by cursor next raw key value batch",
  "cursor: open cursor count",
  "cursor: open cursor time application (usecs)",
  "cursor: open cursor time internal (usecs)",
  "cursor: range truncate fast-delete candidates in memory or busy",
  "cursor: range truncate fast-delete candidates rejected",
  "cursor: range truncate fast-delete pages",
  "cursor: range truncate fast-delete skipped, all entries already deleted",
  "cursor: range truncate internal page bytes newly dirtied",
  "cursor: range truncate internal pages newly dirtied",
  "data-handle: Layered connection data handles currently active",
  "data-handle: Table connection data handles currently active",
  "data-handle: btree connection data handles currently active",
  "data-handle: checkpoint connection data handles currently active",
  "data-handle: connection data handle size",
  "data-handle: connection data handles currently active",
  "data-handle: connection sweep candidate became referenced",
  "data-handle: connection sweep dead dhandles closed",
  "data-handle: connection sweep dhandles removed from hash list",
  "data-handle: connection sweep expired dhandles closed",
  "data-handle: connection sweep ingest dhandles closed after checkpoint coverage",
  "data-handle: connection sweep time-of-death sets",
  "data-handle: connection sweeps",
  "data-handle: connection sweeps skipped due to checkpoint gathering handles",
  "data-handle: session dhandles swept",
  "data-handle: session sweep attempts",
  "disagg: abandon checkpoints failed",
  "disagg: abandon checkpoints succeeded",
  "disagg: apply checkpoint metadata most recent time (msecs)",
  "disagg: checkpoint metadata compatible version of the most recently picked up checkpoint: 0 "
  "none",
  "disagg: checkpoint metadata compatible version this binary supports",
  "disagg: checkpoint metadata version of the most recently picked up checkpoint: 0 none",
  "disagg: checkpoint metadata version this binary writes",
  "disagg: checkpoint pick-ups deferred for active transaction snapshots",
  "disagg: cold collection pages not added to the victim cache during eviction",
  "disagg: connection reconfiguration",
  "disagg: database size",
  "disagg: drops refused because the table holds unpublished data",
  "disagg: existing file metadata entries updated during checkpoint pick-up",
  "disagg: failed page inserts into the victim cache",
  "disagg: ingest tables created on first open",
  "disagg: ingest-to-stable tombstone escape bytes stripped",
  "disagg: maximum time spent adding a single page to the victim cache, reset per checkpoint "
  "(usecs)",
  "disagg: most recently adopted checkpoint metadata LSN",
  "disagg: most recently delivered checkpoint metadata LSN",
  "disagg: new file metadata entries inserted during checkpoint pick-up",
  "disagg: oldest schema operation currently awaiting a checkpoint, age since publish (secs)",
  "disagg: oldest schema operation currently awaiting publish, age (secs)",
  "disagg: pages added to the victim cache",
  "disagg: pages added to the victim cache by application threads",
  "disagg: pick up checkpoint most recent time (msecs)",
  "disagg: pick up checkpoint time at startup (msecs)",
  "disagg: role leader",
  "disagg: schema operations currently awaiting a checkpoint",
  "disagg: schema operations currently awaiting publish",
  "disagg: snapshots rebuilt after racing a checkpoint pick-up or role change",
  "disagg: stable tombstone encoding mode: 0 not yet determined, 1 legacy escaped, 2 unescaped",
  "disagg: step down in progress",
  "disagg: step down most recent time (msecs)",
  "disagg: step downs attempted",
  "disagg: step downs completed",
  "disagg: step up checkpoint restart most recent time (msecs)",
  "disagg: step up deferred checkpoint pickup retries before stepping up",
  "disagg: step up deferred checkpoint pickup retry most recent time (msecs)",
  "disagg: step up in progress",
  "disagg: step up ingest table clear truncates retried after a conflict",
  "disagg: step up ingest table drain bytes moved to stable tables",
  "disagg: step up ingest table drain keys with orphan removes skipped",
  "disagg: step up ingest table drain most recent time (msecs)",
  "disagg: step up ingest tables drained",
  "disagg: step up missing stable table create most recent time (msecs)",
  "disagg: step up missing stable tables created",
  "disagg: step up most recent time (msecs)",
  "disagg: tables created without a stable constituent while the step-down timestamp is set",
  "disagg: time application threads spent adding pages to the victim cache (usecs)",
  "disagg: time spent adding pages to the victim cache (usecs)",
  "disagg: time spent creating ingest tables on first open (usecs)",
  "disagg: time the most recently adopted checkpoint spent deferred, zero if adopted on delivery "
  "(msecs)",
  "disagg: unpublished schema operations canceled by a drop",
  "layered: Layered table cursor insert operations",
  "layered: Layered table cursor modify operations",
  "layered: Layered table cursor next operations",
  "layered: Layered table cursor next operations from the ingest btrees",
  "layered: Layered table cursor next operations from the stable btrees",
  "layered: Layered table cursor opens the stable btree for the first time",
  "layered: Layered table cursor prev operations",
  "layered: Layered table cursor prev operations from the ingest btrees",
  "layered: Layered table cursor prev operations from the stable btrees",
  "layered: Layered table cursor remove operations",
  "layered: Layered table cursor reopens the stable btree (role change or checkpoint advance)",
  "layered: Layered table cursor search near operations",
  "layered: Layered table cursor search near operations from the ingest btrees",
  "layered: Layered table cursor search near operations from the stable btrees",
  "layered: Layered table cursor search operations",
  "layered: Layered table cursor search operations from the ingest btrees",
  "layered: Layered table cursor search operations from the stable btrees",
  "layered: Layered table cursor stable open raced a checkpoint pickup",
  "layered: Layered table cursor stable open refused to preserve a transaction snapshot",
  "layered: Layered table cursor stable open retried after racing a step-down",
  "layered: Layered table cursor update operations",
  "layered: Layered table cursor walk restoration attempts after prepare conflicts",
  "layered: Layered table live stable open refused on a follower",
  "layered: Layered table stable values beginning with the tombstone byte sequence and ending with "
  "a non-tombstone byte",
  "layered: Layered table stable values beginning with the tombstone byte sequence and ending with "
  "a tombstone byte",
  "layered: Layered table stable values equal to the tombstone byte sequence",
  "layered: Layered table stable values equal to three tombstone bytes",
  "layered: checkpoints performed on this table by the layered table manager",
  "layered: cursor blind remove operations on a follower",
  "layered: cursor blind remove operations on a key already removed locally",
  "layered: disagg pick up checkpoints failed",
  "layered: disagg pick up checkpoints succeeded",
  "layered: follower truncate ingest tombstones written",
  "layered: how many log applications the layered table manager applied on this tree",
  "layered: how many log applications the layered table manager skipped on this tree",
  "layered: how many previously-applied LSNs the layered table manager skipped on this tree",
  "layered: number of checkpoints picked up by a follower",
  "layered: the number of tables the layered table manager has open",
  "layered: the number of times the truncate list was searched",
  "layered: the number of times truncate list garbage collection ran with a valid prune timestamp",
  "layered: the number of truncate list entries removed by garbage collection",
  "layered: the number of truncate list entries walked during search",
  "layered: truncate list entries examined by garbage collection",
  "layered: truncate list entries inserted",
  "layered: truncate list entries removed by clearing",
  "layered: truncate list entries removed by transaction rollback",
  "layered: truncate list searches that completed with a matching range",
  "layered: truncate list searches that completed without a matching range",
  "layered: truncate list write conflicts",
  "live-restore: number of bytes copied from the source to the destination",
  "live-restore: number of files remaining for migration completion",
  "live-restore: number of reads from the source database",
  "live-restore: source read latency histogram (bucket 1) - 0-1ms",
  "live-restore: source read latency histogram (bucket 2) - 2-4ms",
  "live-restore: source read latency histogram (bucket 3) - 5-9ms",
  "live-restore: source read latency histogram (bucket 4) - 10-49ms",
  "live-restore: source read latency histogram (bucket 5) - 50-99ms",
  "live-restore: source read latency histogram (bucket 6) - 100-249ms",
  "live-restore: source read latency histogram (bucket 7) - 250-499ms",
  "live-restore: source read latency histogram (bucket 8) - 500-999ms",
  "live-restore: source read latency histogram (bucket 9) - 1000ms+",
  "live-restore: source read latency histogram total (msecs)",
  "live-restore: state",
  "load-control: number of read operations rejected due to load control",
  "load-control: number of write operations rejected due to load control",
  "load-control: read load at the system level",
  "load-control: write load at the system level",
  "lock: btree page lock acquisitions",
  "lock: btree page lock application thread wait time (usecs)",
  "lock: btree page lock internal thread wait time (usecs)",
  "lock: checkpoint lock acquisitions",
  "lock: checkpoint lock application thread wait time (usecs)",
  "lock: checkpoint lock internal thread wait time (usecs)",
  "lock: dhandle lock application thread time waiting (usecs)",
  "lock: dhandle lock internal thread time waiting (usecs)",
  "lock: dhandle read lock acquisitions",
  "lock: dhandle write lock acquisitions",
  "lock: metadata lock acquisitions",
  "lock: metadata lock application thread wait time (usecs)",
  "lock: metadata lock internal thread wait time (usecs)",
  "lock: schema lock acquisitions",
  "lock: schema lock application thread wait time (usecs)",
  "lock: schema lock internal thread wait time (usecs)",
  "lock: table lock application thread time waiting for the table lock (usecs)",
  "lock: table lock internal thread time waiting for the table lock (usecs)",
  "lock: table read lock acquisitions",
  "lock: table write lock acquisitions",
  "lock: truncate list lock application thread wait time (usecs)",
  "lock: truncate list lock internal thread wait time (usecs)",
  "lock: truncate list read lock acquisitions",
  "lock: truncate list write lock acquisitions",
  "lock: txn global lock application thread time waiting (usecs)",
  "lock: txn global lock internal thread time waiting (usecs)",
  "lock: txn global read lock acquisitions",
  "lock: txn global write lock acquisitions",
  "log: busy returns attempting to switch slots",
  "log: force log remove time sleeping (usecs)",
  "log: log bytes of payload data",
  "log: log bytes written",
  "log: log files manually zero-filled",
  "log: log flush operations",
  "log: log force write operations",
  "log: log force write operations skipped",
  "log: log records compressed",
  "log: log records not compressed",
  "log: log records too small to compress",
  "log: log release advances write LSN",
  "log: log scan operations",
  "log: log scan records requiring two reads",
  "log: log server thread advances write LSN",
  "log: log server thread write LSN walk skipped",
  "log: log sync operations",
  "log: log sync time duration (usecs)",
  "log: log sync_dir operations",
  "log: log sync_dir time duration (usecs)",
  "log: log write operations",
  "log: logging bytes consolidated",
  "log: maximum log file size",
  "log: number of pre-allocated log files to create",
  "log: pre-allocated log files not ready and missed",
  "log: pre-allocated log files prepared",
  "log: pre-allocated log files used",
  "log: records processed by log scan",
  "log: slot close lost race",
  "log: slot close unbuffered waits",
  "log: slot closures",
  "log: slot join atomic update races",
  "log: slot join calls atomic updates raced",
  "log: slot join calls did not yield",
  "log: slot join calls found active slot closed",
  "log: slot join calls slept",
  "log: slot join calls yielded",
  "log: slot join found active slot closed",
  "log: slot joins yield time (usecs)",
  "log: slot transitions unable to find free slot",
  "log: slot unbuffered writes",
  "log: total in-memory size of compressed records",
  "log: total log buffer size",
  "log: total size of compressed records",
  "log: written slots coalesced",
  "log: yields waiting for previous log file close",
  "perf: block manager read latency histogram (bucket 1) - 0-1ms",
  "perf: block manager read latency histogram (bucket 2) - 2-4ms",
  "perf: block manager read latency histogram (bucket 3) - 5-9ms",
  "perf: block manager read latency histogram (bucket 4) - 10-49ms",
  "perf: block manager read latency histogram (bucket 5) - 50-99ms",
  "perf: block manager read latency histogram (bucket 6) - 100-249ms",
  "perf: block manager read latency histogram (bucket 7) - 250-499ms",
  "perf: block manager read latency histogram (bucket 8) - 500-999ms",
  "perf: block manager read latency histogram (bucket 9) - 1000ms+",
  "perf: block manager read latency histogram total (msecs)",
  "perf: block manager write latency histogram (bucket 1) - 0-1ms",
  "perf: block manager write latency histogram (bucket 2) - 2-4ms",
  "perf: block manager write latency histogram (bucket 3) - 5-9ms",
  "perf: block manager write latency histogram (bucket 4) - 10-49ms",
  "perf: block manager write latency histogram (bucket 5) - 50-99ms",
  "perf: block manager write latency histogram (bucket 6) - 100-249ms",
  "perf: block manager write latency histogram (bucket 7) - 250-499ms",
  "perf: block manager write latency histogram (bucket 8) - 500-999ms",
  "perf: block manager write latency histogram (bucket 9) - 1000ms+",
  "perf: block manager write latency histogram total (msecs)",
  "perf: disagg block manager read latency histogram (bucket 1) - 50-99us",
  "perf: disagg block manager read latency histogram (bucket 2) - 100-249us",
  "perf: disagg block manager read latency histogram (bucket 3) - 250-499us",
  "perf: disagg block manager read latency histogram (bucket 4) - 500-999us",
  "perf: disagg block manager read latency histogram (bucket 5) - 1000-2499us",
  "perf: disagg block manager read latency histogram (bucket 6) - 2500-4999us",
  "perf: disagg block manager read latency histogram (bucket 7) - 5000-9999us",
  "perf: disagg block manager read latency histogram (bucket 8) - 10000us+",
  "perf: disagg block manager read latency histogram total (usecs)",
  "perf: disagg block manager write latency histogram (bucket 1) - 50-99us",
  "perf: disagg block manager write latency histogram (bucket 2) - 100-249us",
  "perf: disagg block manager write latency histogram (bucket 3) - 250-499us",
  "perf: disagg block manager write latency histogram (bucket 4) - 500-999us",
  "perf: disagg block manager write latency histogram (bucket 5) - 1000-2499us",
  "perf: disagg block manager write latency histogram (bucket 6) - 2500-4999us",
  "perf: disagg block manager write latency histogram (bucket 7) - 5000-9999us",
  "perf: disagg block manager write latency histogram (bucket 8) - 10000us+",
  "perf: disagg block manager write latency histogram total (usecs)",
  "perf: file system read latency histogram (bucket 1) - 0-1ms",
  "perf: file system read latency histogram (bucket 2) - 2-4ms",
  "perf: file system read latency histogram (bucket 3) - 5-9ms",
  "perf: file system read latency histogram (bucket 4) - 10-49ms",
  "perf: file system read latency histogram (bucket 5) - 50-99ms",
  "perf: file system read latency histogram (bucket 6) - 100-249ms",
  "perf: file system read latency histogram (bucket 7) - 250-499ms",
  "perf: file system read latency histogram (bucket 8) - 500-999ms",
  "perf: file system read latency histogram (bucket 9) - 1000ms+",
  "perf: file system read latency histogram total (msecs)",
  "perf: file system write latency histogram (bucket 1) - 0-1ms",
  "perf: file system write latency histogram (bucket 2) - 2-4ms",
  "perf: file system write latency histogram (bucket 3) - 5-9ms",
  "perf: file system write latency histogram (bucket 4) - 10-49ms",
  "perf: file system write latency histogram (bucket 5) - 50-99ms",
  "perf: file system write latency histogram (bucket 6) - 100-249ms",
  "perf: file system write latency histogram (bucket 7) - 250-499ms",
  "perf: file system write latency histogram (bucket 8) - 500-999ms",
  "perf: file system write latency histogram (bucket 9) - 1000ms+",
  "perf: file system write latency histogram total (msecs)",
  "perf: internal page deltas reconstruct latency histogram (bucket 1) - 0-100us",
  "perf: internal page deltas reconstruct latency histogram (bucket 2) - 100-249us",
  "perf: internal page deltas reconstruct latency histogram (bucket 3) - 250-499us",
  "perf: internal page deltas reconstruct latency histogram (bucket 4) - 500-999us",
  "perf: internal page deltas reconstruct latency histogram (bucket 5) - 1000-2499us",
  "perf: internal page deltas reconstruct latency histogram (bucket 6) - 2500-4999us",
  "perf: internal page deltas reconstruct latency histogram (bucket 7) - 5000-9999us",
  "perf: internal page deltas reconstruct latency histogram (bucket 8) - 10000us+",
  "perf: internal page deltas reconstruct latency histogram total (usecs)",
  "perf: leaf page deltas reconstruct latency histogram (bucket 1) - 0-100us",
  "perf: leaf page deltas reconstruct latency histogram (bucket 2) - 100-249us",
  "perf: leaf page deltas reconstruct latency histogram (bucket 3) - 250-499us",
  "perf: leaf page deltas reconstruct latency histogram (bucket 4) - 500-999us",
  "perf: leaf page deltas reconstruct latency histogram (bucket 5) - 1000-2499us",
  "perf: leaf page deltas reconstruct latency histogram (bucket 6) - 2500-4999us",
  "perf: leaf page deltas reconstruct latency histogram (bucket 7) - 5000-9999us",
  "perf: leaf page deltas reconstruct latency histogram (bucket 8) - 10000us+",
  "perf: leaf page deltas reconstruct latency histogram total (usecs)",
  "perf: operation read latency histogram (bucket 1) - 0-100us",
  "perf: operation read latency histogram (bucket 2) - 100-249us",
  "perf: operation read latency histogram (bucket 3) - 250-499us",
  "perf: operation read latency histogram (bucket 4) - 500-999us",
  "perf: operation read latency histogram (bucket 5) - 1000-2499us",
  "perf: operation read latency histogram (bucket 6) - 2500-4999us",
  "perf: operation read latency histogram (bucket 7) - 5000-9999us",
  "perf: operation read latency histogram (bucket 8) - 10000us+",
  "perf: operation read latency histogram total (usecs)",
  "perf: operation write latency histogram (bucket 1) - 0-100us",
  "perf: operation write latency histogram (bucket 2) - 100-249us",
  "perf: operation write latency histogram (bucket 3) - 250-499us",
  "perf: operation write latency histogram (bucket 4) - 500-999us",
  "perf: operation write latency histogram (bucket 5) - 1000-2499us",
  "perf: operation write latency histogram (bucket 6) - 2500-4999us",
  "perf: operation write latency histogram (bucket 7) - 5000-9999us",
  "perf: operation write latency histogram (bucket 8) - 10000us+",
  "perf: operation write latency histogram total (usecs)",
  "prefetch: could not perform pre-fetch on internal page",
  "prefetch: could not perform pre-fetch on ref without the pre-fetch flag set",
  "prefetch: pre-fetch attempted, session has pre-fetching enabled",
  "prefetch: pre-fetch not repeating for recently pre-fetched ref",
  "prefetch: pre-fetch not triggered after single disk read",
  "prefetch: pre-fetch not triggered as there is no valid dhandle",
  "prefetch: pre-fetch not triggered due to disk read count",
  "prefetch: pre-fetch not triggered due to internal session",
  "prefetch: pre-fetch not triggered due to special btree handle",
  "prefetch: pre-fetch not triggered, pre-fetch queue is full",
  "prefetch: pre-fetch page not on disk when reading",
  "prefetch: pre-fetch pages queued",
  "prefetch: pre-fetch pages read in background",
  "prefetch: pre-fetch session check passed, pre-fetch work issued to btree",
  "prefetch: pre-fetch skipped reading in a page due to harmless error",
  "prefetch: pre-fetch skipped traversal of internal page due to active split generation",
  "reconciliation: VLCS pages explicitly reconciled as empty",
  "reconciliation: approximate byte size of timestamps in pages written",
  "reconciliation: approximate byte size of transaction IDs in pages written",
  "reconciliation: average length of delta chain on internal page with deltas",
  "reconciliation: average length of delta chain on leaf page with deltas",
  "reconciliation: changes since prior reconciliation (bucket 1) between 1 and 5",
  "reconciliation: changes since prior reconciliation (bucket 2) between 6 and 10",
  "reconciliation: changes since prior reconciliation (bucket 3) between 11 and 20",
  "reconciliation: changes since prior reconciliation (bucket 4) between 21 and 50",
  "reconciliation: changes since prior reconciliation (bucket 5) between 51 and 100",
  "reconciliation: changes since prior reconciliation (bucket 6) between 101 and 200",
  "reconciliation: changes since prior reconciliation (bucket 7) between 201 and 500",
  "reconciliation: changes since prior reconciliation (bucket 8) greater than 500",
  "reconciliation: cursor next/prev calls during HS wrapup search_near",
  "reconciliation: deleted child references discarded",
  "reconciliation: free page ID due to failed page replacement reconciliation in disagg",
  "reconciliation: full internal pages written instead of a page delta",
  "reconciliation: full internal pages written instead of a page delta for the shared history "
  "store",
  "reconciliation: full leaf pages written instead of a page delta",
  "reconciliation: full leaf pages written instead of a page delta for the shared history store",
  "reconciliation: ingest btree reconciliation keeps the aborted prepare updates",
  "reconciliation: internal page delta keys deleted",
  "reconciliation: internal page delta keys updated/inserted",
  "reconciliation: internal page deltas written",
  "reconciliation: internal page deltas written for the shared history store",
  "reconciliation: internal page multi-block writes",
  "reconciliation: leaf page deltas written",
  "reconciliation: leaf page deltas written for the shared history store",
  "reconciliation: leaf page multi-block writes",
  "reconciliation: leaf-page overflow keys",
  "reconciliation: max deltas seen on internal page during reconciliation",
  "reconciliation: max deltas seen on leaf page during reconciliation",
  "reconciliation: maximum milliseconds spent in a reconciliation call",
  "reconciliation: maximum milliseconds spent in building a disk image in a reconciliation",
  "reconciliation: maximum milliseconds spent in moving updates to the history store in a "
  "reconciliation",
  "reconciliation: number of keys that are garbage collected from the disk images in the ingest "
  "btrees for disaggregated storage",
  "reconciliation: number of keys that are garbage collected from the update chains in the ingest "
  "btrees for disaggregated storage",
  "reconciliation: overflow values written",
  "reconciliation: page deltas rejected because the delta chain would be larger than the maximum "
  "disaggregated write size",
  "reconciliation: page deltas rejected due to invalid page ID",
  "reconciliation: page deltas rejected due to max consecutive limit",
  "reconciliation: page deltas rejected due to multiblock reconciliation",
  "reconciliation: page deltas rejected due to non-single page in previous reconciliation",
  "reconciliation: page deltas rejected due to size threshold",
  "reconciliation: page deltas rejected due to too many keys removed from the disk image",
  "reconciliation: page deltas rejected due to zero entries",
  "reconciliation: page deltas rejected: build function returned false (disabled, in-memory split, "
  "or internal page constraints not met)",
  "reconciliation: page reconciliation calls",
  "reconciliation: page reconciliation calls for eviction",
  "reconciliation: page reconciliation calls for pages between 1 and 10MB",
  "reconciliation: page reconciliation calls for pages between 10 and 100MB",
  "reconciliation: page reconciliation calls for pages between 100MB and 1GB",
  "reconciliation: page reconciliation calls for pages over 1GB",
  "reconciliation: page reconciliation calls that resulted in values with prepared transaction "
  "metadata",
  "reconciliation: page reconciliation calls that resulted in values with timestamps",
  "reconciliation: page reconciliation calls that resulted in values with transaction ids",
  "reconciliation: pages deleted",
  "reconciliation: pages eligible for delta generation",
  "reconciliation: pages written including an aggregated newest start durable timestamp",
  "reconciliation: pages written including an aggregated newest stop durable timestamp",
  "reconciliation: pages written including an aggregated newest stop timestamp",
  "reconciliation: pages written including an aggregated newest stop transaction ID",
  "reconciliation: pages written including an aggregated newest transaction ID",
  "reconciliation: pages written including an aggregated oldest start timestamp",
  "reconciliation: pages written including an aggregated prepare",
  "reconciliation: pages written including at least one prepare state",
  "reconciliation: pages written including at least one start durable timestamp",
  "reconciliation: pages written including at least one start timestamp",
  "reconciliation: pages written including at least one start transaction ID",
  "reconciliation: pages written including at least one stop durable timestamp",
  "reconciliation: pages written including at least one stop timestamp",
  "reconciliation: pages written including at least one stop transaction ID",
  "reconciliation: pages written with at least one internal page delta",
  "reconciliation: pages written with at least one leaf page delta",
  "reconciliation: records written including a prepare state",
  "reconciliation: records written including a start durable timestamp",
  "reconciliation: records written including a start timestamp",
  "reconciliation: records written including a start transaction ID",
  "reconciliation: records written including a stop durable timestamp",
  "reconciliation: records written including a stop timestamp",
  "reconciliation: records written including a stop transaction ID",
  "reconciliation: split bytes currently awaiting free",
  "reconciliation: split objects currently awaiting free",
  "reconciliation: writes skipped in disaggregated storage",
  "session: history store verify number of btrees checked against the data store",
  "session: open session count",
  "session: session query timestamp calls",
  "session: table alter failed calls",
  "session: table alter successful calls",
  "session: table alter triggering checkpoint calls",
  "session: table alter unchanged and skipped",
  "session: table compact conflicted with checkpoint",
  "session: table compact dhandle successful calls",
  "session: table compact failed calls",
  "session: table compact failed calls due to cache pressure",
  "session: table compact in-memory page footprint rewritten by compaction",
  "session: table compact passes",
  "session: table compact pulled into eviction",
  "session: table compact running",
  "session: table compact skipped as process would not reduce file size",
  "session: table compact successful calls",
  "session: table compact timeout",
  "session: table create failed calls",
  "session: table create successful calls",
  "session: table create with import failed calls",
  "session: table create with import repair calls",
  "session: table create with import successful calls",
  "session: table drop deferred operations applied",
  "session: table drop deferred operations pending",
  "session: table drop failed calls",
  "session: table drop successful calls",
  "session: table publish failed calls",
  "session: table publish successful calls",
  "session: table salvage failed calls",
  "session: table salvage successful calls",
  "session: table truncate failed calls",
  "session: table truncate successful calls",
  "session: table verify failed calls",
  "session: table verify number of history store keys checked against the data store",
  "session: table verify successful calls",
  "thread-state: active filesystem fsync calls",
  "thread-state: active filesystem read calls",
  "thread-state: active filesystem write calls",
  "thread-yield: application thread eviction used the published checkpoint snapshot for visibility",
  "thread-yield: application thread operations waiting for cache",
  "thread-yield: application thread operations waiting for interruptible cache eviction",
  "thread-yield: application thread operations waiting for mandatory cache eviction",
  "thread-yield: application thread snapshot refreshed for eviction",
  "thread-yield: application thread time waiting for cache (usecs)",
  "thread-yield: application thread time waiting for interruptible cache eviction (usecs)",
  "thread-yield: application thread time waiting for mandatory cache eviction (usecs)",
  "thread-yield: connection close blocked waiting for transaction state stabilization",
  "thread-yield: data handle lock yielded",
  "thread-yield: get reference for page index and slot time sleeping (usecs)",
  "thread-yield: page access yielded due to prepare state change",
  "thread-yield: page acquire busy blocked",
  "thread-yield: page acquire eviction blocked",
  "thread-yield: page acquire locked blocked",
  "thread-yield: page acquire read blocked",
  "thread-yield: page acquire time sleeping (usecs)",
  "thread-yield: page delete rollback time sleeping for state change (usecs)",
  "thread-yield: page reconciliation yielded due to child modification",
  "thread-yield: page split and restart read",
  "thread-yield: pages skipped during read due to deleted state",
  "transaction: Number of prepared updates",
  "transaction: Number of prepared updates committed",
  "transaction: Number of prepared updates repeated on the same key",
  "transaction: Number of prepared updates rolled back",
  "transaction: a reader raced with a prepared transaction commit and skipped an update or updates",
  "transaction: number of times overflow removed value is read",
  "transaction: oldest pinned transaction ID rolled back for eviction",
  "transaction: oldest transaction ID rolled back for eviction",
  "transaction: prepared transactions",
  "transaction: prepared transactions committed",
  "transaction: prepared transactions currently active",
  "transaction: prepared transactions rolled back",
  "transaction: query timestamp calls",
  "transaction: race to read prepared update retry",
  "transaction: rollback to stable applied btrees",
  "transaction: rollback to stable calls",
  "transaction: rollback to stable history store keys that would have been swept in non-dryrun "
  "mode",
  "transaction: rollback to stable history store records with stop timestamps older than newer "
  "records",
  "transaction: rollback to stable inconsistent checkpoint",
  "transaction: rollback to stable keys removed",
  "transaction: rollback to stable keys restored",
  "transaction: rollback to stable keys that would have been removed in non-dryrun mode",
  "transaction: rollback to stable keys that would have been restored in non-dryrun mode",
  "transaction: rollback to stable pages visited",
  "transaction: rollback to stable prepared fast truncations that would have been rolled back in "
  "non-dryrun mode",
  "transaction: rollback to stable restored tombstones from history store",
  "transaction: rollback to stable restored updates from history store",
  "transaction: rollback to stable rolled back prepared fast truncations",
  "transaction: rollback to stable skipped btrees",
  "transaction: rollback to stable skipping delete rle",
  "transaction: rollback to stable skipping stable rle",
  "transaction: rollback to stable sweeping history store keys",
  "transaction: rollback to stable tombstones from history store that would have been restored in "
  "non-dryrun mode",
  "transaction: rollback to stable tree walk skipping pages",
  "transaction: rollback to stable updates aborted",
  "transaction: rollback to stable updates from history store that would have been restored in "
  "non-dryrun mode",
  "transaction: rollback to stable updates removed from history store",
  "transaction: rollback to stable updates that would have been aborted in non-dryrun mode",
  "transaction: rollback to stable updates that would have been removed from history store in "
  "non-dryrun mode",
  "transaction: sessions scanned in each walk of concurrent sessions",
  "transaction: set timestamp calls",
  "transaction: set timestamp durable calls",
  "transaction: set timestamp durable updates",
  "transaction: set timestamp force calls",
  "transaction: set timestamp global oldest timestamp set to be more recent than the global stable "
  "timestamp",
  "transaction: set timestamp oldest calls",
  "transaction: set timestamp oldest updates",
  "transaction: set timestamp stable calls",
  "transaction: set timestamp stable disaggregated schema epoch calls",
  "transaction: set timestamp stable disaggregated schema epoch updates",
  "transaction: set timestamp stable updates",
  "transaction: step-down disaggregated schema epoch is currently set",
  "transaction: step-down timestamp is currently set",
  "transaction: transaction begins",
  "transaction: transaction checkpoint history store file duration (usecs)",
  "transaction: transaction global checkpoint timestamp",
  "transaction: transaction global durable timestamp",
  "transaction: transaction global last checkpoint disaggregated schema epoch",
  "transaction: transaction global last running timestamp",
  "transaction: transaction global newest timestamp",
  "transaction: transaction global oldest timestamp",
  "transaction: transaction global pinned timestamp",
  "transaction: transaction global stable disaggregated schema epoch",
  "transaction: transaction global stable timestamp",
  "transaction: transaction global version cursor timestamp",
  "transaction: transaction number of older readers older than oldest timestamp",
  "transaction: transaction range of IDs currently pinned",
  "transaction: transaction range of IDs currently pinned by a checkpoint",
  "transaction: transaction range of timestamps currently pinned",
  "transaction: transaction range of timestamps pinned by a checkpoint",
  "transaction: transaction range of timestamps pinned by the oldest active read timestamp",
  "transaction: transaction range of timestamps pinned by the oldest timestamp",
  "transaction: transaction read timestamp of the oldest active reader",
  "transaction: transaction rollback to stable currently running",
  "transaction: transaction walk of concurrent sessions",
  "transaction: transactions committed",
  "transaction: transactions rolled back",
  "transaction: transactions rolled back because their own dirty content exceeds the eviction "
  "updates or dirty trigger",
  "transaction: truncate operations rolled back because they pinned too much dirty cache",
  "transaction: update conflicts",
  "transaction: write transactions rolled back for straddling the step-down timestamp setting "
  "boundary",
  "verify: block addresses verified",
  "verify: btrees verified",
  "verify: bytes verified",
  "verify: disaggregated storage block manager time (usecs)",
  "verify: disk image time (usecs)",
  "verify: disk images verified",
  "verify: history store keys verified",
  "verify: history store time (usecs)",
  "verify: keys verified",
  "verify: overflow items verified",
  "verify: pages verified",
  "verify: progress state",
  "verify: row key order time (usecs)",
};

int
__wt_stat_connection_desc(WT_CURSOR_STAT *cst, int slot, const char **p)
{
    WT_UNUSED(cst);
    *p = __stats_connection_desc[slot];
    return (0);
}

static const int __stats_connection_otel_counters[] = {
  WT_STAT_CONN_CACHE_BYTES_READ,
  WT_STAT_CONN_CACHE_BYTES_WRITE,
  WT_STAT_CONN_EVICTION_WORKER_EVICT_ATTEMPT,
  WT_STAT_CONN_EVICTION_WORKER_EVICT_FAIL,
  WT_STAT_CONN_EVICTION_GET_REF_EMPTY,
  WT_STAT_CONN_EVICTION_APP_ATTEMPT,
  WT_STAT_CONN_EVICTION_APP_FAIL,
  WT_STAT_CONN_CACHE_READ,
  WT_STAT_CONN_CACHE_PAGES_REQUESTED,
  WT_STAT_CONN_CURSOR_INSERT,
  WT_STAT_CONN_DISAGG_STEP_UP_INGEST_DRAIN_ORPHAN_REMOVE,
  WT_STAT_CONN_LAYERED_CURS_BLIND_REMOVE_FOLLOWER,
  WT_STAT_CONN_LAYERED_CURS_BLIND_REMOVE_INGEST_DELETED,
  WT_STAT_CONN_VERIFY_BLOCK_ADDRESSES,
  WT_STAT_CONN_VERIFY_BTREES,
  WT_STAT_CONN_VERIFY_BYTES,
  WT_STAT_CONN_VERIFY_DISAGG_BM_TIME,
  WT_STAT_CONN_VERIFY_DSK_IMAGE_TIME,
  WT_STAT_CONN_VERIFY_DSK_IMAGES,
  WT_STAT_CONN_VERIFY_HS_KEYS,
  WT_STAT_CONN_VERIFY_HS_TIME,
  WT_STAT_CONN_VERIFY_KEYS,
  WT_STAT_CONN_VERIFY_OVERFLOW,
  WT_STAT_CONN_VERIFY_PAGES,
  WT_STAT_CONN_VERIFY_ROW_KEY_ORDER_TIME,
};

static const int __stats_connection_otel_gauges[] = {
  WT_STAT_CONN_CACHE_BYTES_INUSE,
  WT_STAT_CONN_EVICTION_EMPTY_SCORE,
  WT_STAT_CONN_EVICTION_ACTIVE_WORKERS,
  WT_STAT_CONN_EVICTION_STABLE_STATE_WORKERS,
  WT_STAT_CONN_CACHE_BYTES_MAX,
  WT_STAT_CONN_CACHE_PAGES_INUSE,
  WT_STAT_CONN_CACHE_BYTES_DIRTY,
  WT_STAT_CONN_CHECKPOINT_TIME_RECENT,
  WT_STAT_CONN_DH_CONN_HANDLE_COUNT,
  WT_STAT_CONN_DISAGG_SCHEMA_AWAITING_CHECKPOINT_OLDEST,
  WT_STAT_CONN_DISAGG_SCHEMA_AWAITING_PUBLISH_OLDEST,
  WT_STAT_CONN_DISAGG_SCHEMA_AWAITING_CHECKPOINT,
  WT_STAT_CONN_DISAGG_SCHEMA_AWAITING_PUBLISH,
  WT_STAT_CONN_VERIFY_STATE,
};

static const int __stats_connection_otel_histograms[] = {
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_LT2,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_LT5,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_LT10,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_LT50,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_GT1000,
  WT_STAT_CONN_PERF_HIST_FSREAD_LATENCY_TOTAL_MSECS,
};

static const int __stats_connection_otel_none[] = {
  WT_STAT_CONN_AUTOCOMMIT_READONLY_RETRY,
  WT_STAT_CONN_AUTOCOMMIT_UPDATE_RETRY,
  WT_STAT_CONN_BACKGROUND_COMPACT_FAIL,
  WT_STAT_CONN_BACKGROUND_COMPACT_FAIL_CACHE_PRESSURE,
  WT_STAT_CONN_BACKGROUND_COMPACT_INTERRUPTED,
  WT_STAT_CONN_BACKGROUND_COMPACT_EMA,
  WT_STAT_CONN_BACKGROUND_COMPACT_BYTES_RECOVERED,
  WT_STAT_CONN_BACKGROUND_COMPACT_RUNNING,
  WT_STAT_CONN_BACKGROUND_COMPACT_SKIPPED_EXCLUDE,
  WT_STAT_CONN_BACKGROUND_COMPACT_SKIPPED_SMALL_FILE,
  WT_STAT_CONN_BACKGROUND_COMPACT_SKIPPED,
  WT_STAT_CONN_BACKGROUND_COMPACT_SKIPPED_UNSUCCESSFUL,
  WT_STAT_CONN_BACKGROUND_COMPACT_SKIPPED_NO_SUCH_FILE,
  WT_STAT_CONN_BACKGROUND_COMPACT_SKIPPED_MISSING_PERMISSIONS,
  WT_STAT_CONN_BACKGROUND_COMPACT_SLEEP_CACHE_PRESSURE,
  WT_STAT_CONN_BACKGROUND_COMPACT_SUCCESS,
  WT_STAT_CONN_BACKGROUND_COMPACT_TIMEOUT,
  WT_STAT_CONN_BACKGROUND_COMPACT_FILES_TRACKED,
  WT_STAT_CONN_BACKUP_CURSOR_OPEN,
  WT_STAT_CONN_BACKUP_DUP_OPEN,
  WT_STAT_CONN_BACKUP_GRANULARITY,
  WT_STAT_CONN_BACKUP_BITS_CLR,
  WT_STAT_CONN_BACKUP_INCREMENTAL,
  WT_STAT_CONN_BACKUP_START,
  WT_STAT_CONN_BACKUP_BLOCKS,
  WT_STAT_CONN_BACKUP_BLOCKS_COMPRESSED,
  WT_STAT_CONN_BACKUP_BLOCKS_UNCOMPRESSED,
  WT_STAT_CONN_DISAGG_BLOCK_HS_BYTE_READ,
  WT_STAT_CONN_DISAGG_BLOCK_HS_BYTE_WRITE,
  WT_STAT_CONN_DISAGG_BLOCK_GET,
  WT_STAT_CONN_DISAGG_BLOCK_GET_COLD,
  WT_STAT_CONN_DISAGG_BLOCK_HS_GET,
  WT_STAT_CONN_DISAGG_BLOCK_PLH_PUT_FAILED,
  WT_STAT_CONN_DISAGG_BLOCK_PAGE_DISCARD,
  WT_STAT_CONN_DISAGG_BLOCK_PUT,
  WT_STAT_CONN_DISAGG_BLOCK_PUT_COLD,
  WT_STAT_CONN_DISAGG_BLOCK_HS_PUT,
  WT_STAT_CONN_DISAGG_BLOCK_READ_AHEAD_FRONTIER,
  WT_STAT_CONN_BLOCK_PRELOAD,
  WT_STAT_CONN_BLOCK_READ,
  WT_STAT_CONN_BLOCK_WRITE,
  WT_STAT_CONN_BLOCK_BYTE_READ,
  WT_STAT_CONN_BLOCK_BYTE_READ_INTL,
  WT_STAT_CONN_BLOCK_BYTE_READ_INTL_DISK,
  WT_STAT_CONN_BLOCK_BYTE_READ_LEAF,
  WT_STAT_CONN_BLOCK_BYTE_READ_LEAF_DISK,
  WT_STAT_CONN_BLOCK_BYTE_READ_MMAP,
  WT_STAT_CONN_BLOCK_BYTE_READ_SYSCALL,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_SAVED_DELTA_INTL,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_SAVED_DELTA_LEAF,
  WT_STAT_CONN_BLOCK_BYTE_WRITE,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_COMPACT,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_CHECKPOINT,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_INTL_DISK,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_INTL,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_LEAF_DISK,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_LEAF,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_MMAP,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_SYSCALL,
  WT_STAT_CONN_BLOCK_FIRST_SRCH_SEARCHES,
  WT_STAT_CONN_BLOCK_FIRST_SRCH_BUCKETS,
  WT_STAT_CONN_BLOCK_MAP_READ,
  WT_STAT_CONN_BLOCK_BYTE_MAP_READ,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_INTL_DELTA_LT20,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_INTL_DELTA_LT40,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_INTL_DELTA_LT60,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_INTL_DELTA_LT80,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_INTL_DELTA_LT100,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_INTL_DELTA_GT100,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_LEAF_DELTA_LT20,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_LEAF_DELTA_LT40,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_LEAF_DELTA_LT60,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_LEAF_DELTA_LT80,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_LEAF_DELTA_LT100,
  WT_STAT_CONN_BLOCK_BYTE_WRITE_LEAF_DELTA_GT100,
  WT_STAT_CONN_BLOCK_REMAP_FILE_RESIZE,
  WT_STAT_CONN_BLOCK_REMAP_FILE_WRITE,
  WT_STAT_CONN_BLOCK_FIRST_SRCH_WALK_TIME,
  WT_STAT_CONN_EVICTION_APP_BOUNDED_WAIT_EXCEEDED,
  WT_STAT_CONN_EVICTION_INTERRUPTED_BY_APP,
  WT_STAT_CONN_EVICTION_PAGE_LOCKED_INTERRUPTED,
  WT_STAT_CONN_EVICTION_APP_TIME,
  WT_STAT_CONN_CACHE_EVICTION_APP_THREADS_FILL_RATIO_LT_25,
  WT_STAT_CONN_CACHE_EVICTION_APP_THREADS_FILL_RATIO_25_50,
  WT_STAT_CONN_CACHE_EVICTION_APP_THREADS_FILL_RATIO_50_75,
  WT_STAT_CONN_CACHE_EVICTION_APP_THREADS_FILL_RATIO_GT_75,
  WT_STAT_CONN_CACHE_EVICTION_APP_THREADS_SKIP_UPDATES_DIRTY_PAGE,
  WT_STAT_CONN_CACHE_READ_APP_COUNT,
  WT_STAT_CONN_CACHE_READ_APP_TIME,
  WT_STAT_CONN_CACHE_WRITE_APP_COUNT,
  WT_STAT_CONN_CACHE_WRITE_APP_TIME,
  WT_STAT_CONN_CACHE_BYTES_UPDATES,
  WT_STAT_CONN_CACHE_BYTES_UPDATES_INGEST,
  WT_STAT_CONN_CACHE_BYTES_UPDATES_STABLE,
  WT_STAT_CONN_CACHE_BYTES_IMAGE,
  WT_STAT_CONN_CACHE_BYTES_IMAGE_INGEST,
  WT_STAT_CONN_CACHE_BYTES_IMAGE_STABLE,
  WT_STAT_CONN_CACHE_BYTES_HS,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_TOTAL,
  WT_STAT_CONN_CACHE_BYTES_OTHER,
  WT_STAT_CONN_CACHE_SCRUB_IMAGE_BYTES,
  WT_STAT_CONN_CACHE_READ_TRIMMED_BYTES,
  WT_STAT_CONN_CACHE_TOLERANCE_LEVEL,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_CHECKPOINT,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_CHECKPOINT_HS,
  WT_STAT_CONN_CACHE_WRITE_RESTORE_SCRUB_SKIPPED_DIRTY,
  WT_STAT_CONN_CACHE_BYTES_HS_DIRTY,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_DISAGG_DIRTY_INTERNAL_PAGE,
  WT_STAT_CONN_EVICTION_DISAGG_PUBLISH_CLEARED,
  WT_STAT_CONN_EVICTION_SERVER_EVICT_ATTEMPT,
  WT_STAT_CONN_EVICTION_SERVER_EVICT_FAIL,
  WT_STAT_CONN_EVICTION_GET_REF_EMPTY2,
  WT_STAT_CONN_EVICTION_AGGRESSIVE_SET,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_NO_TS_CHECKPOINT_RACE_1,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_NO_TS_CHECKPOINT_RACE_2,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_NO_TS_CHECKPOINT_RACE_3,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_NO_TS_CHECKPOINT_RACE_4,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_REMOVE_HS_RACE_WITH_CHECKPOINT,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_NO_PROGRESS,
  WT_STAT_CONN_EVICTION_WALK_PASSES,
  WT_STAT_CONN_EVICTION_QUEUE_EMPTY,
  WT_STAT_CONN_EVICTION_QUEUE_NOT_EMPTY,
  WT_STAT_CONN_EVICTION_DHANDLE_COMPLETE_WALK,
  WT_STAT_CONN_EVICTION_SERVER_PUSH_PAGES_FAILED_WHEN_FLAGING,
  WT_STAT_CONN_EVICTION_SERVER_PAGES_QUEUED_AHEAD_OF_CHECKPOINT,
  WT_STAT_CONN_EVICTION_SERVER_REFILL_END_LAP_COMPLETE,
  WT_STAT_CONN_EVICTION_SERVER_REFILL_END_INTERRUPTED,
  WT_STAT_CONN_EVICTION_SERVER_REFILL_END_SHUTDOWN,
  WT_STAT_CONN_EVICTION_SERVER_REFILL_END_FILLED,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_INTL_PAGE_NON_AGGRESSIVE,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_PAGES_ALREADY_IN_URGENT_QUEUE,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_PREFETCHED,
  WT_STAT_CONN_EVICTION_ROOT_PAGES_SKIPPED,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_TREES_READ_ONLY,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_HISTORY_STORE_PAGES_WITH_UPDATES_DURING_CHECKPOINT,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_DIRTY_PAGES_DURING_CHECKPOINT,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_DISAGG_TREES_CHECKPOINTED,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_INGEST_TREES,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_INTL_PAGE_WITH_ACTIVE_CHILD,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_METATDATA_WITH_HISTORY,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_STALE_DISAGG_PAGES,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_PAGES_CHECKPOINT_TIMESTAMP,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_PAGES_LAST_RUNNING,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_PAGES_PRUNE_TIMESTAMP,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_PAGES_PRUNE_TIMESTAMP_NOT_MOVE,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_PAGES_RETRY,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_UNWANTED_PAGES,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_PAGES_RESTORED_UNCHANGED,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_TREES_WALK_COMPLETE,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_STABLE_TREES,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_UNWANTED_TREE,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_UNWANTED_TREE_EARLY,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_TREES_TOO_MANY_ACTIVE_WALKS,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_CHECKPOINTING_TREES,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_TREES_STICK_IN_CACHE,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_TREES_EVICTION_DISABLED,
  WT_STAT_CONN_EVICTION_SERVER_SKIP_TREES_NOT_USEFUL_BEFORE,
  WT_STAT_CONN_EVICTION_SERVER_SLEPT,
  WT_STAT_CONN_EVICTION_SERVER_PASS_TIME,
  WT_STAT_CONN_EVICTION_SERVER_REFILL_TIME,
  WT_STAT_CONN_EVICTION_SERVER_SLEPT_TIME,
  WT_STAT_CONN_EVICTION_SERVER_OLDEST_ID_TIME,
  WT_STAT_CONN_EVICTION_SERVER_REFILL_HANDLE_LOCK_TIME,
  WT_STAT_CONN_EVICTION_SERVER_REFILL_TREE_WALK_TIME,
  WT_STAT_CONN_EVICTION_SLOW,
  WT_STAT_CONN_EVICTION_WALK_LEAF_NOTFOUND,
  WT_STAT_CONN_EVICTION_SERVER_WALK_ONE_PAGE_TARGET_UNPRODUCTIVE,
  WT_STAT_CONN_EVICTION_SERVER_WALK_DOMINATING_CACHE,
  WT_STAT_CONN_EVICTION_SERVER_WALK_DOMINATING_CACHE_UNPRODUCTIVE,
  WT_STAT_CONN_EVICTION_STATE,
  WT_STAT_CONN_EVICTION_THRESHOLD_CACHE_FULL_TARGET,
  WT_STAT_CONN_EVICTION_THRESHOLD_CACHE_FULL_TRIGGER,
  WT_STAT_CONN_EVICTION_THRESHOLD_DIRTY_TARGET,
  WT_STAT_CONN_EVICTION_THRESHOLD_DIRTY_TRIGGER,
  WT_STAT_CONN_EVICTION_THRESHOLD_UPDATES_TARGET,
  WT_STAT_CONN_EVICTION_THRESHOLD_UPDATES_TRIGGER,
  WT_STAT_CONN_EVICTION_WALK_SLEEPS,
  WT_STAT_CONN_CACHE_EVICTION_PAGES_QUEUED_UPDATES,
  WT_STAT_CONN_CACHE_EVICTION_PAGES_QUEUED_CLEAN,
  WT_STAT_CONN_CACHE_EVICTION_PAGES_QUEUED_DIRTY,
  WT_STAT_CONN_CACHE_EVICTION_PAGES_SEEN_UPDATES,
  WT_STAT_CONN_CACHE_EVICTION_PAGES_SEEN_CLEAN,
  WT_STAT_CONN_CACHE_EVICTION_PAGES_SEEN_DIRTY,
  WT_STAT_CONN_NPOS_EVICT_WALK_MAX,
  WT_STAT_CONN_EVICTION_RESTORED_POS,
  WT_STAT_CONN_EVICTION_RESTORED_POS_DIFFER,
  WT_STAT_CONN_CACHE_EVICTION_TARGET_PAGE_LT10,
  WT_STAT_CONN_CACHE_EVICTION_TARGET_PAGE_LT32,
  WT_STAT_CONN_CACHE_EVICTION_TARGET_PAGE_GE128,
  WT_STAT_CONN_CACHE_EVICTION_TARGET_PAGE_LT64,
  WT_STAT_CONN_CACHE_EVICTION_TARGET_PAGE_LT128,
  WT_STAT_CONN_CACHE_EVICTION_TARGET_PAGE_REDUCED,
  WT_STAT_CONN_EVICTION_TARGET_STRATEGY_CLEAN,
  WT_STAT_CONN_EVICTION_TARGET_STRATEGY_DIRTY,
  WT_STAT_CONN_EVICTION_TARGET_STRATEGY_UPDATES,
  WT_STAT_CONN_EVICTION_WALKS_ABANDONED,
  WT_STAT_CONN_EVICTION_WALKS_STOPPED,
  WT_STAT_CONN_EVICTION_WALKS_GAVE_UP_NO_TARGETS,
  WT_STAT_CONN_EVICTION_WALKS_GAVE_UP_RATIO,
  WT_STAT_CONN_EVICTION_WALK_RANDOM_RETURNS_NULL_POSITION,
  WT_STAT_CONN_EVICTION_WALKS_ENDED,
  WT_STAT_CONN_EVICTION_WALK_RESTART,
  WT_STAT_CONN_EVICTION_WALK_FROM_ROOT,
  WT_STAT_CONN_EVICTION_WALK_SAVED_POS,
  WT_STAT_CONN_EVICTION_CKPT_SNAPSHOT_DECLINED,
  WT_STAT_CONN_EVICTION_WALKS_ACTIVE,
  WT_STAT_CONN_EVICTION_WALKS_STARTED,
  WT_STAT_CONN_EVICTION_FORCE_NO_RETRY,
  WT_STAT_CONN_EVICTION_FORCE_HS_FAIL,
  WT_STAT_CONN_EVICTION_FORCE_HS,
  WT_STAT_CONN_EVICTION_FORCE_HS_SUCCESS,
  WT_STAT_CONN_EVICTION_FORCE_INGEST_SUCCESS,
  WT_STAT_CONN_EVICTION_FORCE_CLEAN,
  WT_STAT_CONN_EVICTION_FORCE_DIRTY,
  WT_STAT_CONN_EVICTION_FORCE_LONG_UPDATE_LIST,
  WT_STAT_CONN_EVICTION_FORCE_DELETE,
  WT_STAT_CONN_EVICTION_FORCE_INGEST_FAIL,
  WT_STAT_CONN_EVICTION_FORCE,
  WT_STAT_CONN_EVICTION_FORCE_FAIL,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_PRUNE_TIMESTAMP,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_HAZARD,
  WT_STAT_CONN_CACHE_HAZARD_CHECKS,
  WT_STAT_CONN_CACHE_HAZARD_WALKS,
  WT_STAT_CONN_CACHE_HAZARD_MAX,
  WT_STAT_CONN_CACHE_EVICTION_HS_CURSOR_NOT_CACHED,
  WT_STAT_CONN_CACHE_HS_INSERT,
  WT_STAT_CONN_CACHE_HS_INSERT_RESTART,
  WT_STAT_CONN_CACHE_HS_KEY_PROCESSED,
  WT_STAT_CONN_CACHE_HS_ONDISK_MAX,
  WT_STAT_CONN_CACHE_HS_ONDISK,
  WT_STAT_CONN_CACHE_HS_READ,
  WT_STAT_CONN_CACHE_HS_READ_MISS,
  WT_STAT_CONN_CACHE_HS_READ_SQUASH,
  WT_STAT_CONN_CACHE_HS_ORDER_LOSE_DURABLE_TIMESTAMP,
  WT_STAT_CONN_CACHE_HS_KEY_TRUNCATE_RTS_UNSTABLE,
  WT_STAT_CONN_CACHE_HS_KEY_TRUNCATE_RTS,
  WT_STAT_CONN_CACHE_HS_BTREE_TRUNCATE,
  WT_STAT_CONN_CACHE_HS_KEY_TRUNCATE,
  WT_STAT_CONN_CACHE_HS_ORDER_REMOVE,
  WT_STAT_CONN_CACHE_HS_KEY_TRUNCATE_ONPAGE_REMOVAL,
  WT_STAT_CONN_CACHE_HS_BTREE_TRUNCATE_DRYRUN,
  WT_STAT_CONN_CACHE_HS_KEY_TRUNCATE_RTS_UNSTABLE_DRYRUN,
  WT_STAT_CONN_CACHE_HS_KEY_TRUNCATE_RTS_DRYRUN,
  WT_STAT_CONN_CACHE_HS_UPDATE_PROCESSED,
  WT_STAT_CONN_CACHE_HS_ORDER_REINSERT,
  WT_STAT_CONN_CACHE_HS_WRITE_SQUASH,
  WT_STAT_CONN_CACHE_INMEM_SPLITTABLE,
  WT_STAT_CONN_CACHE_INMEM_SPLIT,
  WT_STAT_CONN_CACHE_INMEM_SPLIT_INGEST,
  WT_STAT_CONN_EVICTION_INGEST_SUCCESS,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_INTERNAL_PAGE_SPLIT,
  WT_STAT_CONN_CACHE_EVICTION_INTERNAL,
  WT_STAT_CONN_EVICTION_INTERNAL_PAGES_QUEUED,
  WT_STAT_CONN_CACHE_READ_INTERNAL,
  WT_STAT_CONN_EVICTION_INTERNAL_PAGES_SEEN,
  WT_STAT_CONN_EVICTION_INTERNAL_PAGES_ALREADY_QUEUED,
  WT_STAT_CONN_CACHE_EVICTION_SPLIT_INTERNAL,
  WT_STAT_CONN_CACHE_PAGES_INUSE_LEAF,
  WT_STAT_CONN_CACHE_READ_LEAF,
  WT_STAT_CONN_CACHE_EVICTION_SPLIT_LEAF,
  WT_STAT_CONN_CACHE_EVICTION_RANDOM_SAMPLE_INMEM_ROOT,
  WT_STAT_CONN_EVICTION_MAXIMUM_CLEAN_PAGE_SIZE_PER_CHECKPOINT,
  WT_STAT_CONN_EVICTION_MAXIMUM_DIRTY_PAGE_SIZE_PER_CHECKPOINT,
  WT_STAT_CONN_EVICTION_MAXIMUM_UNVISITED_GEN_GAP,
  WT_STAT_CONN_EVICTION_MAXIMUM_UNVISITED_GEN_GAP_PER_CHECKPOINT,
  WT_STAT_CONN_EVICTION_MAXIMUM_VISITED_GEN_GAP,
  WT_STAT_CONN_EVICTION_MAXIMUM_VISITED_GEN_GAP_PER_CHECKPOINT,
  WT_STAT_CONN_EVICTION_MAXIMUM_MILLISECONDS,
  WT_STAT_CONN_EVICTION_MAXIMUM_MILLISECONDS_PER_CHECKPOINT,
  WT_STAT_CONN_EVICTION_MAXIMUM_ATTEMPTS_TO_QUEUE_PAGE,
  WT_STAT_CONN_EVICTION_MAXIMUM_ATTEMPTS_TO_EVICT_PAGE,
  WT_STAT_CONN_EVICTION_MAXIMUM_UPDATES_PAGE_SIZE_PER_CHECKPOINT,
  WT_STAT_CONN_EVICTION_APP_DIRTY_ATTEMPT,
  WT_STAT_CONN_EVICTION_APP_DIRTY_FAIL,
  WT_STAT_CONN_CACHE_EVICTION_DIRTY,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_MULTI_BLOCK_RECONCILIATION_DURING_CHECKPOINT,
  WT_STAT_CONN_NPOS_READ_WALK_MAX,
  WT_STAT_CONN_CACHE_READ_INTERNAL_DELTA,
  WT_STAT_CONN_CACHE_READ_LEAF_DELTA,
  WT_STAT_CONN_CACHE_EVICTION_TRIGGER_DIRTY_REACHED,
  WT_STAT_CONN_CACHE_EVICTION_TRIGGER_REACHED,
  WT_STAT_CONN_CACHE_EVICTION_TRIGGER_UPDATES_REACHED,
  WT_STAT_CONN_CACHE_CAS_BTREE_MAX_LSN_RACE,
  WT_STAT_CONN_CACHE_OBSOLETE_UPDATES_REMOVED,
  WT_STAT_CONN_EVICTION_TIMED_OUT_OPS,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_OVERFLOW_KEYS,
  WT_STAT_CONN_CACHE_READ_OVERFLOW,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_MATERIALIZATION,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_DISAGG_NEXT_CHECKPOINT,
  WT_STAT_CONN_CACHE_EVICTION_DEEPEN,
  WT_STAT_CONN_CACHE_WRITE_HS,
  WT_STAT_CONN_EVICTION_PAGES_REMAINING_IN_QUEUE,
  WT_STAT_CONN_EVICTION_CONSIDER_PREFETCH,
  WT_STAT_CONN_CACHE_PAGES_INUSE_INGEST,
  WT_STAT_CONN_CACHE_PAGES_INUSE_STABLE,
  WT_STAT_CONN_CACHE_TRUNCATE_TXN_UNCOMMITTED_BYTES,
  WT_STAT_CONN_CACHE_EVICTION_DIRTY_OBSOLETE_TW,
  WT_STAT_CONN_CACHE_EVICTION_AHEAD_OF_LAST_MATERIALIZED_LSN,
  WT_STAT_CONN_EVICTION_PAGES_IN_PARALLEL_WITH_CHECKPOINT,
  WT_STAT_CONN_EVICTION_PAGES_ORDINARY_QUEUED,
  WT_STAT_CONN_EVICTION_PAGES_QUEUED_POST_LRU,
  WT_STAT_CONN_EVICTION_PAGES_QUEUED_URGENT,
  WT_STAT_CONN_EVICTION_PAGES_QUEUED_OLDEST,
  WT_STAT_CONN_EVICTION_PAGES_QUEUED_URGENT_HS_DIRTY,
  WT_STAT_CONN_CACHE_READ_DELETED,
  WT_STAT_CONN_CACHE_READ_DELETED_PREPARED,
  WT_STAT_CONN_CACHE_READ_CHECKPOINT,
  WT_STAT_CONN_CACHE_READ_TRIMMED,
  WT_STAT_CONN_EVICTION_CLEAR_ORDINARY,
  WT_STAT_CONN_CACHE_PAGES_PREFETCH,
  WT_STAT_CONN_CACHE_PAGES_REQUESTED_INTERNAL,
  WT_STAT_CONN_CACHE_PAGES_REQUESTED_LEAF,
  WT_STAT_CONN_CACHE_PAGES_REQUESTED_HS,
  WT_STAT_CONN_CACHE_EVICTION_PAGES_SEEN,
  WT_STAT_CONN_EVICTION_PAGES_ALREADY_QUEUED,
  WT_STAT_CONN_EVICTION_FAIL,
  WT_STAT_CONN_EVICTION_FAIL_ACTIVE_CHILDREN_ON_AN_INTERNAL_PAGE,
  WT_STAT_CONN_EVICTION_FAIL_IN_RECONCILIATION,
  WT_STAT_CONN_EVICTION_FAIL_CHECKPOINT_NO_TS,
  WT_STAT_CONN_EVICTION_FAIL_INGEST,
  WT_STAT_CONN_EVICTION_WALK,
  WT_STAT_CONN_CACHE_SCRUB_IMAGE_PAGES,
  WT_STAT_CONN_CACHE_EVICTION_MULTIBLOCK_CHECKPOINT_FLAGGED,
  WT_STAT_CONN_CACHE_EVICTION_MULTIBLOCK_SPLIT_RE_RECONCILED,
  WT_STAT_CONN_CACHE_WRITE,
  WT_STAT_CONN_CACHE_WRITE_RESTORE_SCRUB_CHECKPOINT,
  WT_STAT_CONN_CACHE_WRITE_RESTORE_INVISIBLE,
  WT_STAT_CONN_CACHE_WRITE_RESTORE_SCRUB,
  WT_STAT_CONN_CACHE_TOP_DIRTY_PCT,
  WT_STAT_CONN_CACHE_TOP5_DIRTY_PCT,
  WT_STAT_CONN_CACHE_TOP_UPDATES_PCT,
  WT_STAT_CONN_CACHE_TOP5_UPDATES_PCT,
  WT_STAT_CONN_CACHE_TOP_INUSE_PCT,
  WT_STAT_CONN_CACHE_TOP5_INUSE_PCT,
  WT_STAT_CONN_CACHE_OVERHEAD,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_PRECISE_CHECKPOINT,
  WT_STAT_CONN_CACHE_EVICT_SPLIT_FAILED_LOCK,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_RECENTLY_MODIFIED,
  WT_STAT_CONN_CACHE_SCRUB_RESTORE,
  WT_STAT_CONN_CACHE_REVERSE_SPLITS,
  WT_STAT_CONN_CACHE_REVERSE_SPLITS_SKIPPED_VLCS,
  WT_STAT_CONN_CACHE_SHARED_DSK_LOCK_CONTENTION,
  WT_STAT_CONN_CACHE_SHARED_DSK_BYTES_DUPLICATE,
  WT_STAT_CONN_CACHE_SHARED_DSK_HASH_SIZE,
  WT_STAT_CONN_CACHE_SHARED_DSK_HIT,
  WT_STAT_CONN_CACHE_SHARED_DSK_MISS,
  WT_STAT_CONN_CACHE_EVICTION_HS_SHARED_CURSOR_NOT_CACHED,
  WT_STAT_CONN_CACHE_READ_DELTA_UPDATES,
  WT_STAT_CONN_CACHE_READ_RESTORED_TOMBSTONE_BYTES,
  WT_STAT_CONN_CACHE_HS_INSERT_FULL_UPDATE,
  WT_STAT_CONN_CACHE_HS_INSERT_REVERSE_MODIFY,
  WT_STAT_CONN_EVICTION_REFILL_WAITERS,
  WT_STAT_CONN_EVICTION_WORKER_LOCK_WAIT_TIME,
  WT_STAT_CONN_EVICTION_REENTRY_HS_EVICTION_MILLISECONDS,
  WT_STAT_CONN_CACHE_BYTES_INTERNAL,
  WT_STAT_CONN_CACHE_BYTES_INTERNAL_INGEST,
  WT_STAT_CONN_CACHE_BYTES_INTERNAL_STABLE,
  WT_STAT_CONN_CACHE_BYTES_LEAF,
  WT_STAT_CONN_CACHE_BYTES_LEAF_INGEST,
  WT_STAT_CONN_CACHE_BYTES_LEAF_STABLE,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_INGEST,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_STABLE,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_INTERNAL,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_INTERNAL_INGEST,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_INTERNAL_STABLE,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_LEAF,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_LEAF_INGEST,
  WT_STAT_CONN_CACHE_BYTES_DIRTY_LEAF_STABLE,
  WT_STAT_CONN_CACHE_PAGES_DIRTY,
  WT_STAT_CONN_CACHE_PAGES_DIRTY_INGEST,
  WT_STAT_CONN_CACHE_PAGES_DIRTY_STABLE,
  WT_STAT_CONN_CACHE_TREES_16MB_256MB,
  WT_STAT_CONN_CACHE_TREES_1MB_16MB,
  WT_STAT_CONN_CACHE_TREES_GE_256MB,
  WT_STAT_CONN_CACHE_TREES_DIRTY_LEAF,
  WT_STAT_CONN_CACHE_TREES_LT_1MB,
  WT_STAT_CONN_CACHE_TREES_NO_LEAF,
  WT_STAT_CONN_CACHE_EVICTION_BLOCKED_UNCOMMITTED_TRUNCATE,
  WT_STAT_CONN_CACHE_EVICTION_CLEAN,
  WT_STAT_CONN_CACHE_BYTES_HS_UPDATES,
  WT_STAT_CONN_CACHE_UPDATES_TXN_UNCOMMITTED_BYTES,
  WT_STAT_CONN_CACHE_UPDATES_TXN_UNCOMMITTED_COUNT,
  WT_STAT_CONN_FSYNC_ALL_FH_TOTAL,
  WT_STAT_CONN_FSYNC_ALL_FH,
  WT_STAT_CONN_FSYNC_ALL_TIME,
  WT_STAT_CONN_CAPACITY_BYTES_READ,
  WT_STAT_CONN_CAPACITY_BYTES_CKPT,
  WT_STAT_CONN_CAPACITY_BYTES_EVICT,
  WT_STAT_CONN_CAPACITY_BYTES_LOG,
  WT_STAT_CONN_CAPACITY_BYTES_WRITTEN,
  WT_STAT_CONN_CAPACITY_THRESHOLD,
  WT_STAT_CONN_CAPACITY_TIME_TOTAL,
  WT_STAT_CONN_CAPACITY_TIME_CKPT,
  WT_STAT_CONN_CAPACITY_TIME_EVICT,
  WT_STAT_CONN_CAPACITY_TIME_LOG,
  WT_STAT_CONN_CAPACITY_TIME_READ,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_THREAD_START,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_THREAD_STOP,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_PAGES_DELETED_NOT_VISIBLE_ALL,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_DURATION,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_HANDLE_PROCESSED,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_INMEM_PAGES_VISITED,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_PAGES_EVICT,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_PAGES_OBSOLETE_TW,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_PAGES_READ_RECLAIM_SPACE,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_PAGES_READ_OBSOLETE_TW,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_PAGES_REMOVED,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_PAGES_WALK_SKIPPED,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_PAGES_VISITED,
  WT_STAT_CONN_CHECKPOINT_CLEANUP_SUCCESS,
  WT_STAT_CONN_CHECKPOINT_SNAPSHOT_ACQUIRED,
  WT_STAT_CONN_CHECKPOINT_SKIPPED,
  WT_STAT_CONN_CHECKPOINT_FSYNC_POST,
  WT_STAT_CONN_CHECKPOINT_FSYNC_POST_DURATION,
  WT_STAT_CONN_CHECKPOINT_GENERATION,
  WT_STAT_CONN_CHECKPOINT_TIME_MAX,
  WT_STAT_CONN_CHECKPOINT_DISAGG_METADATA_APPLY,
  WT_STAT_CONN_CHECKPOINT_DISAGG_METADATA_UNSTABLE,
  WT_STAT_CONN_CHECKPOINT_TIME_MIN,
  WT_STAT_CONN_CHECKPOINT_HANDLE_DROP_DURATION,
  WT_STAT_CONN_CHECKPOINT_HANDLE_DURATION,
  WT_STAT_CONN_CHECKPOINT_HANDLE_APPLY_DURATION,
  WT_STAT_CONN_CHECKPOINT_HANDLE_SKIP_DURATION,
  WT_STAT_CONN_CHECKPOINT_HANDLE_LOCK_DURATION,
  WT_STAT_CONN_CHECKPOINT_HANDLE_APPLIED,
  WT_STAT_CONN_CHECKPOINT_HANDLE_DROPPED,
  WT_STAT_CONN_CHECKPOINT_HANDLE_LOCKED,
  WT_STAT_CONN_CHECKPOINT_HANDLE_SKIPPED,
  WT_STAT_CONN_CHECKPOINT_HANDLE_WALKED,
  WT_STAT_CONN_CHECKPOINT_PAGES_RECONCILED_BYTES,
  WT_STAT_CONN_CHECKPOINTS_API,
  WT_STAT_CONN_CHECKPOINTS_COMPACT,
  WT_STAT_CONN_CHECKPOINT_SYNC,
  WT_STAT_CONN_CHECKPOINT_PRESYNC,
  WT_STAT_CONN_CHECKPOINT_HS_PAGES_RECONCILED,
  WT_STAT_CONN_CHECKPOINT_HS_PAGES_SKIPPED_NEW_DIRTY,
  WT_STAT_CONN_CHECKPOINT_PAGES_VISITED_INTERNAL,
  WT_STAT_CONN_CHECKPOINT_PAGES_VISITED_LEAF,
  WT_STAT_CONN_CHECKPOINT_PAGES_RECONCILED,
  WT_STAT_CONN_CHECKPOINT_PARALLEL_PAGES_RECONCILED,
  WT_STAT_CONN_CHECKPOINT_PAGES_RECONCILIATION_SKIPPED_EVICT_SNAPSHOT,
  WT_STAT_CONN_CHECKPOINT_PREP_RUNNING,
  WT_STAT_CONN_CHECKPOINT_PREP_MAX,
  WT_STAT_CONN_CHECKPOINT_PREP_MIN,
  WT_STAT_CONN_CHECKPOINT_PREP_RECENT,
  WT_STAT_CONN_CHECKPOINT_PREP_TOTAL,
  WT_STAT_CONN_CHECKPOINT_STATE,
  WT_STAT_CONN_CHECKPOINT_SCRUB_TARGET,
  WT_STAT_CONN_CHECKPOINT_SCRUB_MAX,
  WT_STAT_CONN_CHECKPOINT_SCRUB_MIN,
  WT_STAT_CONN_CHECKPOINT_SCRUB_RECENT,
  WT_STAT_CONN_CHECKPOINT_SCRUB_TOTAL,
  WT_STAT_CONN_CHECKPOINT_DISAGG_METADATA_DRAIN_TIME,
  WT_STAT_CONN_CHECKPOINT_STEPDOWN_TIME_MAX,
  WT_STAT_CONN_CHECKPOINT_STEPDOWN_TIME_MIN,
  WT_STAT_CONN_CHECKPOINT_STEPDOWN_TIME_RECENT,
  WT_STAT_CONN_CHECKPOINT_STEPDOWN_TIME_TOTAL,
  WT_STAT_CONN_CHECKPOINT_STOP_STRESS_ACTIVE,
  WT_STAT_CONN_CHECKPOINT_SYNC_REC_PCT,
  WT_STAT_CONN_CHECKPOINT_TREE_DURATION,
  WT_STAT_CONN_CHECKPOINT_PARALLEL_WAIT_TIME,
  WT_STAT_CONN_CHECKPOINT_WALK_TIME,
  WT_STAT_CONN_CHECKPOINTS_TOTAL_FAILED,
  WT_STAT_CONN_CHECKPOINTS_TOTAL_SUCCEED,
  WT_STAT_CONN_CHECKPOINT_TIME_TOTAL,
  WT_STAT_CONN_CHECKPOINT_REC_STABLE_WRITE,
  WT_STAT_CONN_CHECKPOINT_WAIT_REDUCE_DIRTY,
  WT_STAT_CONN_COND_AUTO_WAIT_RESET,
  WT_STAT_CONN_COND_AUTO_WAIT,
  WT_STAT_CONN_COND_AUTO_WAIT_SKIPPED,
  WT_STAT_CONN_BTREE_OPEN,
  WT_STAT_CONN_COND_SIGNAL_N_SIGNALS,
  WT_STAT_CONN_COND_SIGNAL_N_BROADCAST,
  WT_STAT_CONN_TIME_TRAVEL,
  WT_STAT_CONN_FILE_OPEN,
  WT_STAT_CONN_BUCKETS_DH,
  WT_STAT_CONN_BUCKETS,
  WT_STAT_CONN_MEMORY_ALLOCATION,
  WT_STAT_CONN_MEMORY_FREE,
  WT_STAT_CONN_MEMORY_GROW,
  WT_STAT_CONN_NO_SESSION_SWEEP_5MIN,
  WT_STAT_CONN_NO_SESSION_SWEEP_60MIN,
  WT_STAT_CONN_COND_WAIT,
  WT_STAT_CONN_RWLOCK_READ,
  WT_STAT_CONN_RWLOCK_WRITE,
  WT_STAT_CONN_FSYNC_IO,
  WT_STAT_CONN_READ_IO,
  WT_STAT_CONN_WRITE_IO,
  WT_STAT_CONN_CURSOR_TREE_WALK_DEL_LEAF_PAGE_SKIP,
  WT_STAT_CONN_CURSOR_NEXT_SKIP_TOTAL,
  WT_STAT_CONN_CURSOR_PREV_SKIP_TOTAL,
  WT_STAT_CONN_CURSOR_SKIP_HS_CUR_POSITION,
  WT_STAT_CONN_CURSOR_TREE_WALK_READ_ONLY_DEL_INTERNAL_PAGE_SKIP,
  WT_STAT_CONN_CURSOR_TREE_WALK_INMEM_DEL_PAGE_SKIP,
  WT_STAT_CONN_CURSOR_TREE_WALK_ONDISK_DEL_INTERNAL_PAGE_SKIP,
  WT_STAT_CONN_CURSOR_TREE_WALK_ONDISK_DEL_PAGE_SKIP,
  WT_STAT_CONN_CURSOR_SEARCH_NEAR_PREFIX_FAST_PATHS,
  WT_STAT_CONN_CURSOR_TREE_WALK_SKIP_LOCK_CONTENDED,
  WT_STAT_CONN_CURSOR_REPOSITION_FAILED,
  WT_STAT_CONN_CURSOR_REPOSITION,
  WT_STAT_CONN_CURSOR_BULK_COUNT,
  WT_STAT_CONN_CURSOR_CACHED_COUNT,
  WT_STAT_CONN_CURSOR_BOUND_ERROR,
  WT_STAT_CONN_CURSOR_BOUNDS_RESET,
  WT_STAT_CONN_CURSOR_BOUNDS_COMPARISONS,
  WT_STAT_CONN_CURSOR_BOUNDS_NEXT_UNPOSITIONED,
  WT_STAT_CONN_CURSOR_BOUNDS_NEXT_EARLY_EXIT,
  WT_STAT_CONN_CURSOR_BOUNDS_PREV_UNPOSITIONED,
  WT_STAT_CONN_CURSOR_BOUNDS_PREV_EARLY_EXIT,
  WT_STAT_CONN_CURSOR_BOUNDS_SEARCH_EARLY_EXIT,
  WT_STAT_CONN_CURSOR_BOUNDS_SEARCH_NEAR_REPOSITIONED_CURSOR,
  WT_STAT_CONN_CURSOR_INSERT_BULK,
  WT_STAT_CONN_CURSOR_CACHE_ERROR,
  WT_STAT_CONN_CURSOR_CACHE,
  WT_STAT_CONN_CURSOR_CLOSE_ERROR,
  WT_STAT_CONN_CURSOR_COMPARE_ERROR,
  WT_STAT_CONN_CURSOR_CREATE,
  WT_STAT_CONN_CURSOR_EQUALS_ERROR,
  WT_STAT_CONN_CURSOR_GET_KEY_ERROR,
  WT_STAT_CONN_CURSOR_GET_VALUE_ERROR,
  WT_STAT_CONN_CURSOR_INSERT_ERROR,
  WT_STAT_CONN_CURSOR_INSERT_BYTES,
  WT_STAT_CONN_CURSOR_LARGEST_KEY_ERROR,
  WT_STAT_CONN_CURSOR_MODIFY,
  WT_STAT_CONN_CURSOR_MODIFY_ERROR,
  WT_STAT_CONN_CURSOR_MODIFY_BYTES,
  WT_STAT_CONN_CURSOR_MODIFY_BYTES_TOUCH,
  WT_STAT_CONN_CURSOR_NEXT,
  WT_STAT_CONN_CURSOR_NEXT_ERROR,
  WT_STAT_CONN_CURSOR_NEXT_HS_TOMBSTONE,
  WT_STAT_CONN_CURSOR_NEXT_SKIP_LT_100,
  WT_STAT_CONN_CURSOR_NEXT_SKIP_GE_100,
  WT_STAT_CONN_CURSOR_NEXT_RANDOM_ERROR,
  WT_STAT_CONN_CURSOR_NEXT_RAW_KV_BATCH,
  WT_STAT_CONN_CURSOR_NEXT_RAW_KV_BATCH_ERROR,
  WT_STAT_CONN_CURSOR_RESTART,
  WT_STAT_CONN_CURSOR_PREV,
  WT_STAT_CONN_CURSOR_PREV_ERROR,
  WT_STAT_CONN_CURSOR_PREV_HS_TOMBSTONE,
  WT_STAT_CONN_CURSOR_PREV_SKIP_GE_100,
  WT_STAT_CONN_CURSOR_PREV_SKIP_LT_100,
  WT_STAT_CONN_CURSOR_RECONFIGURE_ERROR,
  WT_STAT_CONN_CURSOR_REMOVE,
  WT_STAT_CONN_CURSOR_REMOVE_ERROR,
  WT_STAT_CONN_CURSOR_REMOVE_BYTES,
  WT_STAT_CONN_CURSOR_REOPEN_ERROR,
  WT_STAT_CONN_CURSOR_RESERVE,
  WT_STAT_CONN_CURSOR_RESERVE_ERROR,
  WT_STAT_CONN_CURSOR_RESET,
  WT_STAT_CONN_CURSOR_RESET_ERROR,
  WT_STAT_CONN_CURSOR_SEARCH,
  WT_STAT_CONN_CURSOR_SEARCH_ERROR,
  WT_STAT_CONN_CURSOR_SEARCH_HS,
  WT_STAT_CONN_CURSOR_SEARCH_NEAR,
  WT_STAT_CONN_CURSOR_SEARCH_NEAR_ERROR,
  WT_STAT_CONN_CURSOR_SWEEP_BUCKETS,
  WT_STAT_CONN_CURSOR_SWEEP_CLOSED,
  WT_STAT_CONN_CURSOR_SWEEP_EXAMINED,
  WT_STAT_CONN_CURSOR_SWEEP,
  WT_STAT_CONN_CURSOR_TRUNCATE,
  WT_STAT_CONN_CURSOR_TRUNCATE_KEYS_DELETED,
  WT_STAT_CONN_CURSOR_UPDATE,
  WT_STAT_CONN_CURSOR_UPDATE_ERROR,
  WT_STAT_CONN_CURSOR_UPDATE_BYTES,
  WT_STAT_CONN_CURSOR_UPDATE_BYTES_CHANGED,
  WT_STAT_CONN_CURSOR_WRITE_EXCEEDS_DISAGG_PAGE_LIMIT,
  WT_STAT_CONN_CURSOR_REOPEN,
  WT_STAT_CONN_CURSOR_NEXT_RAW_KV_BATCH_ALLOCATIONS,
  WT_STAT_CONN_CURSOR_NEXT_RAW_KV_BATCH_REQUESTED,
  WT_STAT_CONN_CURSOR_NEXT_RAW_KV_BATCH_RESULT,
  WT_STAT_CONN_CURSOR_OPEN_COUNT,
  WT_STAT_CONN_CURSOR_OPEN_TIME_USER_USECS,
  WT_STAT_CONN_CURSOR_OPEN_TIME_INTERNAL_USECS,
  WT_STAT_CONN_CURSOR_TRUNCATE_FAST_DELETE_FALLBACK_IN_MEMORY,
  WT_STAT_CONN_CURSOR_TRUNCATE_FAST_DELETE_FALLBACK_PAGES,
  WT_STAT_CONN_CURSOR_TRUNCATE_FAST_DELETE_PAGES,
  WT_STAT_CONN_CURSOR_TRUNCATE_FAST_DELETE_PAGES_SKIPPED_ALREADY_DELETED,
  WT_STAT_CONN_CURSOR_TRUNCATE_INTERNAL_BYTES_DIRTIED,
  WT_STAT_CONN_CURSOR_TRUNCATE_INTERNAL_PAGES_DIRTIED,
  WT_STAT_CONN_DH_CONN_HANDLE_LAYERED_COUNT,
  WT_STAT_CONN_DH_CONN_HANDLE_TABLE_COUNT,
  WT_STAT_CONN_DH_CONN_HANDLE_BTREE_COUNT,
  WT_STAT_CONN_DH_CONN_HANDLE_CHECKPOINT_COUNT,
  WT_STAT_CONN_DH_CONN_HANDLE_SIZE,
  WT_STAT_CONN_DH_SWEEP_REF,
  WT_STAT_CONN_DH_SWEEP_DEAD_CLOSE,
  WT_STAT_CONN_DH_SWEEP_REMOVE,
  WT_STAT_CONN_DH_SWEEP_EXPIRED_CLOSE,
  WT_STAT_CONN_DH_SWEEP_INGEST_CLOSE,
  WT_STAT_CONN_DH_SWEEP_TOD,
  WT_STAT_CONN_DH_SWEEPS,
  WT_STAT_CONN_DH_SWEEP_SKIP_CKPT,
  WT_STAT_CONN_DH_SESSION_HANDLES,
  WT_STAT_CONN_DH_SESSION_SWEEPS,
  WT_STAT_CONN_DISAGG_ABANDON_CHECKPOINT_FAILED,
  WT_STAT_CONN_DISAGG_ABANDON_CHECKPOINT_SUCCEED,
  WT_STAT_CONN_DISAGG_APPLY_CHECKPOINT_META_TIME,
  WT_STAT_CONN_DISAGG_CHECKPOINT_STORAGE_COMPATIBLE_VERSION,
  WT_STAT_CONN_DISAGG_CHECKPOINT_BINARY_COMPATIBLE_VERSION,
  WT_STAT_CONN_DISAGG_CHECKPOINT_STORAGE_VERSION,
  WT_STAT_CONN_DISAGG_CHECKPOINT_BINARY_VERSION,
  WT_STAT_CONN_DISAGG_CHECKPOINT_DEFER,
  WT_STAT_CONN_DISAGG_VICTIM_CACHE_COLD_NOT_CACHED,
  WT_STAT_CONN_DISAGG_CONN_RECONFIG,
  WT_STAT_CONN_DISAGG_DATABASE_SIZE,
  WT_STAT_CONN_DISAGG_DROP_REFUSED_UNPUBLISHED_DATA,
  WT_STAT_CONN_DISAGG_PICK_UP_FILE_META_UPDATED,
  WT_STAT_CONN_DISAGG_VICTIM_CACHE_PUT_FAILURES,
  WT_STAT_CONN_DISAGG_INGEST_CREATE_ON_OPEN,
  WT_STAT_CONN_DISAGG_INGEST_STABLE_TOMBSTONE_STRIPPED,
  WT_STAT_CONN_DISAGG_VICTIM_CACHE_PUT_TIME_MAX,
  WT_STAT_CONN_DISAGG_CHECKPOINT_META_LSN,
  WT_STAT_CONN_DISAGG_CHECKPOINT_DELIVERED_LSN,
  WT_STAT_CONN_DISAGG_PICK_UP_FILE_META_INSERTED,
  WT_STAT_CONN_DISAGG_VICTIM_CACHE_PUTS,
  WT_STAT_CONN_DISAGG_VICTIM_CACHE_APP_THREAD_PUTS,
  WT_STAT_CONN_DISAGG_PICK_UP_CHECKPOINT_TIME,
  WT_STAT_CONN_DISAGG_PICK_UP_CHECKPOINT_TIME_STARTUP,
  WT_STAT_CONN_DISAGG_ROLE_LEADER,
  WT_STAT_CONN_DISAGG_SNAPSHOT_REBUILD,
  WT_STAT_CONN_DISAGG_STABLE_TOMBSTONE_ENCODING,
  WT_STAT_CONN_DISAGG_STEP_DOWN_IN_PROGRESS,
  WT_STAT_CONN_DISAGG_STEP_DOWN_TIME,
  WT_STAT_CONN_DISAGG_STEP_DOWN_ATTEMPTED,
  WT_STAT_CONN_DISAGG_STEP_DOWN_COMPLETED,
  WT_STAT_CONN_DISAGG_STEP_UP_CHECKPOINT_RESTART_TIME,
  WT_STAT_CONN_DISAGG_STEP_UP_DEFERRED_PICKUP_RETRIES,
  WT_STAT_CONN_DISAGG_STEP_UP_DEFERRED_PICKUP_RETRY_TIME,
  WT_STAT_CONN_DISAGG_STEP_UP_IN_PROGRESS,
  WT_STAT_CONN_DISAGG_STEP_UP_CLEAR_INGEST_RETRY,
  WT_STAT_CONN_DISAGG_STEP_UP_INGEST_DRAIN_BYTES,
  WT_STAT_CONN_DISAGG_STEP_UP_INGEST_DRAIN_TIME,
  WT_STAT_CONN_DISAGG_STEP_UP_INGEST_TABLES_DRAINED,
  WT_STAT_CONN_DISAGG_STEP_UP_MISSING_STABLE_CREATE_TIME,
  WT_STAT_CONN_DISAGG_STEP_UP_MISSING_STABLE_TABLES_CREATED,
  WT_STAT_CONN_DISAGG_STEP_UP_TIME,
  WT_STAT_CONN_DISAGG_STEP_DOWN_WINDOW_CREATES,
  WT_STAT_CONN_DISAGG_VICTIM_CACHE_APP_THREAD_PUT_TIME,
  WT_STAT_CONN_DISAGG_VICTIM_CACHE_PUT_TIME,
  WT_STAT_CONN_DISAGG_INGEST_CREATE_ON_OPEN_TIME,
  WT_STAT_CONN_DISAGG_CHECKPOINT_DEFER_ADOPT_WAIT,
  WT_STAT_CONN_DISAGG_SCHEMA_CANCELED,
  WT_STAT_CONN_LAYERED_CURS_INSERT,
  WT_STAT_CONN_LAYERED_CURS_MODIFY,
  WT_STAT_CONN_LAYERED_CURS_NEXT,
  WT_STAT_CONN_LAYERED_CURS_NEXT_INGEST,
  WT_STAT_CONN_LAYERED_CURS_NEXT_STABLE,
  WT_STAT_CONN_LAYERED_CURS_OPEN_STABLE,
  WT_STAT_CONN_LAYERED_CURS_PREV,
  WT_STAT_CONN_LAYERED_CURS_PREV_INGEST,
  WT_STAT_CONN_LAYERED_CURS_PREV_STABLE,
  WT_STAT_CONN_LAYERED_CURS_REMOVE,
  WT_STAT_CONN_LAYERED_CURS_REOPEN_STABLE,
  WT_STAT_CONN_LAYERED_CURS_SEARCH_NEAR,
  WT_STAT_CONN_LAYERED_CURS_SEARCH_NEAR_INGEST,
  WT_STAT_CONN_LAYERED_CURS_SEARCH_NEAR_STABLE,
  WT_STAT_CONN_LAYERED_CURS_SEARCH,
  WT_STAT_CONN_LAYERED_CURS_SEARCH_INGEST,
  WT_STAT_CONN_LAYERED_CURS_SEARCH_STABLE,
  WT_STAT_CONN_LAYERED_CURS_OPEN_STABLE_CKPT_PICKUP_RACE,
  WT_STAT_CONN_LAYERED_CURS_OPEN_STABLE_REFUSED,
  WT_STAT_CONN_LAYERED_CURS_OPEN_STABLE_STEPDOWN_RACE,
  WT_STAT_CONN_LAYERED_CURS_UPDATE,
  WT_STAT_CONN_LAYERED_CURS_RESTORE_WALK,
  WT_STAT_CONN_LAYERED_STABLE_LIVE_OPEN_REFUSED,
  WT_STAT_CONN_LAYERED_CURS_STABLE_VALUE_TOMBSTONE_PREFIX,
  WT_STAT_CONN_LAYERED_CURS_STABLE_VALUE_TOMBSTONE_SUFFIX,
  WT_STAT_CONN_LAYERED_CURS_STABLE_VALUE_TOMBSTONE,
  WT_STAT_CONN_LAYERED_CURS_STABLE_VALUE_TOMBSTONE_X3,
  WT_STAT_CONN_LAYERED_TABLE_MANAGER_CHECKPOINTS,
  WT_STAT_CONN_LAYERED_TABLE_MANAGER_CHECKPOINTS_DISAGG_PICK_UP_FAILED,
  WT_STAT_CONN_LAYERED_TABLE_MANAGER_CHECKPOINTS_DISAGG_PICK_UP_SUCCEED,
  WT_STAT_CONN_LAYERED_TRUNCATE_INGEST_TOMBSTONES_WRITTEN,
  WT_STAT_CONN_LAYERED_TABLE_MANAGER_LOGOPS_APPLIED,
  WT_STAT_CONN_LAYERED_TABLE_MANAGER_LOGOPS_SKIPPED,
  WT_STAT_CONN_LAYERED_TABLE_MANAGER_SKIP_LSN,
  WT_STAT_CONN_LAYERED_TABLE_MANAGER_CHECKPOINTS_DISAGG_PICK_UP_FOLLOWER,
  WT_STAT_CONN_LAYERED_TABLE_MANAGER_TABLES,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_SEARCH_CALLS,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_GC_RUNS,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_GC_ENTRIES_REMOVED,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_SEARCH_ENTRIES_WALKED,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_GC_ENTRIES_EXAMINED,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_ENTRIES_INSERTED,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_CLEAR_ENTRIES_REMOVED,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_ROLLBACK_ENTRIES_REMOVED,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_SEARCH_HITS,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_SEARCH_MISSES,
  WT_STAT_CONN_LAYERED_TRUNCATE_LIST_WRITE_CONFLICTS,
  WT_STAT_CONN_LIVE_RESTORE_BYTES_COPIED,
  WT_STAT_CONN_LIVE_RESTORE_WORK_REMAINING,
  WT_STAT_CONN_LIVE_RESTORE_SOURCE_READ_COUNT,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_LT2,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_LT5,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_LT10,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_LT50,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_LT100,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_LT250,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_LT500,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_LT1000,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_GT1000,
  WT_STAT_CONN_LIVE_RESTORE_HIST_SOURCE_READ_LATENCY_TOTAL_MSECS,
  WT_STAT_CONN_LIVE_RESTORE_STATE,
  WT_STAT_CONN_READ_REJECT_COUNT,
  WT_STAT_CONN_WRITE_REJECT_COUNT,
  WT_STAT_CONN_READ_LOAD,
  WT_STAT_CONN_WRITE_LOAD,
  WT_STAT_CONN_LOCK_BTREE_PAGE_COUNT,
  WT_STAT_CONN_LOCK_BTREE_PAGE_WAIT_APPLICATION,
  WT_STAT_CONN_LOCK_BTREE_PAGE_WAIT_INTERNAL,
  WT_STAT_CONN_LOCK_CHECKPOINT_COUNT,
  WT_STAT_CONN_LOCK_CHECKPOINT_WAIT_APPLICATION,
  WT_STAT_CONN_LOCK_CHECKPOINT_WAIT_INTERNAL,
  WT_STAT_CONN_LOCK_DHANDLE_WAIT_APPLICATION,
  WT_STAT_CONN_LOCK_DHANDLE_WAIT_INTERNAL,
  WT_STAT_CONN_LOCK_DHANDLE_READ_COUNT,
  WT_STAT_CONN_LOCK_DHANDLE_WRITE_COUNT,
  WT_STAT_CONN_LOCK_METADATA_COUNT,
  WT_STAT_CONN_LOCK_METADATA_WAIT_APPLICATION,
  WT_STAT_CONN_LOCK_METADATA_WAIT_INTERNAL,
  WT_STAT_CONN_LOCK_SCHEMA_COUNT,
  WT_STAT_CONN_LOCK_SCHEMA_WAIT_APPLICATION,
  WT_STAT_CONN_LOCK_SCHEMA_WAIT_INTERNAL,
  WT_STAT_CONN_LOCK_TABLE_WAIT_APPLICATION,
  WT_STAT_CONN_LOCK_TABLE_WAIT_INTERNAL,
  WT_STAT_CONN_LOCK_TABLE_READ_COUNT,
  WT_STAT_CONN_LOCK_TABLE_WRITE_COUNT,
  WT_STAT_CONN_LOCK_TRUNCATE_LIST_WAIT_APPLICATION,
  WT_STAT_CONN_LOCK_TRUNCATE_LIST_WAIT_INTERNAL,
  WT_STAT_CONN_LOCK_TRUNCATE_LIST_READ_COUNT,
  WT_STAT_CONN_LOCK_TRUNCATE_LIST_WRITE_COUNT,
  WT_STAT_CONN_LOCK_TXN_GLOBAL_WAIT_APPLICATION,
  WT_STAT_CONN_LOCK_TXN_GLOBAL_WAIT_INTERNAL,
  WT_STAT_CONN_LOCK_TXN_GLOBAL_READ_COUNT,
  WT_STAT_CONN_LOCK_TXN_GLOBAL_WRITE_COUNT,
  WT_STAT_CONN_LOG_SLOT_SWITCH_BUSY,
  WT_STAT_CONN_LOG_FORCE_REMOVE_SLEEP,
  WT_STAT_CONN_LOG_BYTES_PAYLOAD,
  WT_STAT_CONN_LOG_BYTES_WRITTEN,
  WT_STAT_CONN_LOG_ZERO_FILLS,
  WT_STAT_CONN_LOG_FLUSH,
  WT_STAT_CONN_LOG_FORCE_WRITE,
  WT_STAT_CONN_LOG_FORCE_WRITE_SKIP,
  WT_STAT_CONN_LOG_COMPRESS_WRITES,
  WT_STAT_CONN_LOG_COMPRESS_WRITE_FAILS,
  WT_STAT_CONN_LOG_COMPRESS_SMALL,
  WT_STAT_CONN_LOG_RELEASE_WRITE_LSN,
  WT_STAT_CONN_LOG_SCANS,
  WT_STAT_CONN_LOG_SCAN_REREADS,
  WT_STAT_CONN_LOG_WRITE_LSN,
  WT_STAT_CONN_LOG_WRITE_LSN_SKIP,
  WT_STAT_CONN_LOG_SYNC,
  WT_STAT_CONN_LOG_SYNC_DURATION,
  WT_STAT_CONN_LOG_SYNC_DIR,
  WT_STAT_CONN_LOG_SYNC_DIR_DURATION,
  WT_STAT_CONN_LOG_WRITES,
  WT_STAT_CONN_LOG_SLOT_CONSOLIDATED,
  WT_STAT_CONN_LOG_MAX_FILESIZE,
  WT_STAT_CONN_LOG_PREALLOC_MAX,
  WT_STAT_CONN_LOG_PREALLOC_MISSED,
  WT_STAT_CONN_LOG_PREALLOC_FILES,
  WT_STAT_CONN_LOG_PREALLOC_USED,
  WT_STAT_CONN_LOG_SCAN_RECORDS,
  WT_STAT_CONN_LOG_SLOT_CLOSE_RACE,
  WT_STAT_CONN_LOG_SLOT_CLOSE_UNBUF,
  WT_STAT_CONN_LOG_SLOT_CLOSES,
  WT_STAT_CONN_LOG_SLOT_RACES,
  WT_STAT_CONN_LOG_SLOT_YIELD_RACE,
  WT_STAT_CONN_LOG_SLOT_IMMEDIATE,
  WT_STAT_CONN_LOG_SLOT_YIELD_CLOSE,
  WT_STAT_CONN_LOG_SLOT_YIELD_SLEEP,
  WT_STAT_CONN_LOG_SLOT_YIELD,
  WT_STAT_CONN_LOG_SLOT_ACTIVE_CLOSED,
  WT_STAT_CONN_LOG_SLOT_YIELD_DURATION,
  WT_STAT_CONN_LOG_SLOT_NO_FREE_SLOTS,
  WT_STAT_CONN_LOG_SLOT_UNBUFFERED,
  WT_STAT_CONN_LOG_COMPRESS_MEM,
  WT_STAT_CONN_LOG_BUFFER_SIZE,
  WT_STAT_CONN_LOG_COMPRESS_LEN,
  WT_STAT_CONN_LOG_SLOT_COALESCED,
  WT_STAT_CONN_LOG_CLOSE_YIELDS,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_LT2,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_LT5,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_LT10,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_LT50,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_GT1000,
  WT_STAT_CONN_PERF_HIST_BMREAD_LATENCY_TOTAL_MSECS,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_LT2,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_LT5,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_LT10,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_LT50,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_GT1000,
  WT_STAT_CONN_PERF_HIST_BMWRITE_LATENCY_TOTAL_MSECS,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_LT2500,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_LT5000,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_LT10000,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_GT10000,
  WT_STAT_CONN_PERF_HIST_DISAGGBMREAD_LATENCY_TOTAL_USECS,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_LT2500,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_LT5000,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_LT10000,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_GT10000,
  WT_STAT_CONN_PERF_HIST_DISAGGBMWRITE_LATENCY_TOTAL_USECS,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_LT2,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_LT5,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_LT10,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_LT50,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_GT1000,
  WT_STAT_CONN_PERF_HIST_FSWRITE_LATENCY_TOTAL_MSECS,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_LT2500,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_LT5000,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_LT10000,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_GT10000,
  WT_STAT_CONN_PERF_HIST_INTERNAL_RECONSTRUCT_LATENCY_TOTAL_USECS,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_LT2500,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_LT5000,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_LT10000,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_GT10000,
  WT_STAT_CONN_PERF_HIST_LEAF_RECONSTRUCT_LATENCY_TOTAL_USECS,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_LT2500,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_LT5000,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_LT10000,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_GT10000,
  WT_STAT_CONN_PERF_HIST_OPREAD_LATENCY_TOTAL_USECS,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_LT100,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_LT250,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_LT500,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_LT1000,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_LT2500,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_LT5000,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_LT10000,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_GT10000,
  WT_STAT_CONN_PERF_HIST_OPWRITE_LATENCY_TOTAL_USECS,
  WT_STAT_CONN_PREFETCH_SKIPPED_INTERNAL_PAGE,
  WT_STAT_CONN_PREFETCH_SKIPPED_NO_FLAG_SET,
  WT_STAT_CONN_PREFETCH_ATTEMPTS,
  WT_STAT_CONN_PREFETCH_SKIPPED_SAME_REF,
  WT_STAT_CONN_PREFETCH_DISK_ONE,
  WT_STAT_CONN_PREFETCH_SKIPPED_NO_VALID_DHANDLE,
  WT_STAT_CONN_PREFETCH_SKIPPED_DISK_READ_COUNT,
  WT_STAT_CONN_PREFETCH_SKIPPED_INTERNAL_SESSION,
  WT_STAT_CONN_PREFETCH_SKIPPED_SPECIAL_HANDLE,
  WT_STAT_CONN_PREFETCH_SKIPPED_QUEUE_FULL,
  WT_STAT_CONN_PREFETCH_PAGES_FAIL,
  WT_STAT_CONN_PREFETCH_PAGES_QUEUED,
  WT_STAT_CONN_PREFETCH_PAGES_READ,
  WT_STAT_CONN_PREFETCH_ATTEMPTS_SUCCEEDED,
  WT_STAT_CONN_PREFETCH_SKIPPED_ERROR_OK,
  WT_STAT_CONN_PREFETCH_SKIPPED_INTERNAL_SPLIT_GEN,
  WT_STAT_CONN_REC_VLCS_EMPTIED_PAGES,
  WT_STAT_CONN_REC_TIME_WINDOW_BYTES_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_BYTES_TXN,
  WT_STAT_CONN_REC_AVERAGE_INTERNAL_PAGE_DELTA_CHAIN_LENGTH,
  WT_STAT_CONN_REC_AVERAGE_LEAF_PAGE_DELTA_CHAIN_LENGTH,
  WT_STAT_CONN_REC_PAGE_MODS_LE5,
  WT_STAT_CONN_REC_PAGE_MODS_LE10,
  WT_STAT_CONN_REC_PAGE_MODS_LE20,
  WT_STAT_CONN_REC_PAGE_MODS_LE50,
  WT_STAT_CONN_REC_PAGE_MODS_LE100,
  WT_STAT_CONN_REC_PAGE_MODS_LE200,
  WT_STAT_CONN_REC_PAGE_MODS_LE500,
  WT_STAT_CONN_REC_PAGE_MODS_GT500,
  WT_STAT_CONN_REC_HS_WRAPUP_NEXT_PREV_CALLS,
  WT_STAT_CONN_REC_DELETED_REF_DISCARDED,
  WT_STAT_CONN_REC_FREE_PAGE_ID_DUE_TO_FAILED_REPLACEMENT_RECONCILIATION,
  WT_STAT_CONN_REC_PAGE_FULL_IMAGE_INTERNAL,
  WT_STAT_CONN_REC_PAGE_FULL_IMAGE_SHARED_HS_INTERNAL,
  WT_STAT_CONN_REC_PAGE_FULL_IMAGE_LEAF,
  WT_STAT_CONN_REC_PAGE_FULL_IMAGE_SHARED_HS_LEAF,
  WT_STAT_CONN_REC_INGEST_KEEP_PREPARE_ROLLBACK,
  WT_STAT_CONN_REC_PAGE_DELTA_INTERNAL_KEY_DELETED,
  WT_STAT_CONN_REC_PAGE_DELTA_INTERNAL_KEY_UPDATED,
  WT_STAT_CONN_REC_PAGE_DELTA_INTERNAL,
  WT_STAT_CONN_REC_PAGE_DELTA_SHARED_HS_INTERNAL,
  WT_STAT_CONN_REC_MULTIBLOCK_INTERNAL,
  WT_STAT_CONN_REC_PAGE_DELTA_LEAF,
  WT_STAT_CONN_REC_PAGE_DELTA_SHARED_HS_LEAF,
  WT_STAT_CONN_REC_MULTIBLOCK_LEAF,
  WT_STAT_CONN_REC_OVERFLOW_KEY_LEAF,
  WT_STAT_CONN_REC_MAX_INTERNAL_PAGE_DELTAS,
  WT_STAT_CONN_REC_MAX_LEAF_PAGE_DELTAS,
  WT_STAT_CONN_REC_MAXIMUM_MILLISECONDS,
  WT_STAT_CONN_REC_MAXIMUM_IMAGE_BUILD_MILLISECONDS,
  WT_STAT_CONN_REC_MAXIMUM_HS_WRAPUP_MILLISECONDS,
  WT_STAT_CONN_REC_INGEST_GARBAGE_COLLECTION_KEYS_DISK_IMAGE,
  WT_STAT_CONN_REC_INGEST_GARBAGE_COLLECTION_KEYS_UPDATE_CHAIN,
  WT_STAT_CONN_REC_OVERFLOW_VALUE,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_CHAIN_SIZE,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_INVALID_PAGE_ID,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_MAX_CONSECUTIVE_EXCEEDED,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_MULTIBLOCK,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_NON_SINGLE_PAGE,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_SIZE_THRESHOLD,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_DELETE_THRESHOLD,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_ZERO_ENTRIES,
  WT_STAT_CONN_REC_PAGE_DELTA_REJECTED_BUILD_FAILED,
  WT_STAT_CONN_REC_PAGES,
  WT_STAT_CONN_REC_PAGES_EVICTION,
  WT_STAT_CONN_REC_PAGES_SIZE_1MB_TO_10MB,
  WT_STAT_CONN_REC_PAGES_SIZE_10MB_TO_100MB,
  WT_STAT_CONN_REC_PAGES_SIZE_100MB_TO_1GB,
  WT_STAT_CONN_REC_PAGES_SIZE_1GB_PLUS,
  WT_STAT_CONN_REC_PAGES_WITH_PREPARE,
  WT_STAT_CONN_REC_PAGES_WITH_TS,
  WT_STAT_CONN_REC_PAGES_WITH_TXN,
  WT_STAT_CONN_REC_PAGE_DELETE,
  WT_STAT_CONN_REC_PAGE_DELTA_ELIGIBLE,
  WT_STAT_CONN_REC_TIME_AGGR_NEWEST_START_DURABLE_TS,
  WT_STAT_CONN_REC_TIME_AGGR_NEWEST_STOP_DURABLE_TS,
  WT_STAT_CONN_REC_TIME_AGGR_NEWEST_STOP_TS,
  WT_STAT_CONN_REC_TIME_AGGR_NEWEST_STOP_TXN,
  WT_STAT_CONN_REC_TIME_AGGR_NEWEST_TXN,
  WT_STAT_CONN_REC_TIME_AGGR_OLDEST_START_TS,
  WT_STAT_CONN_REC_TIME_AGGR_PREPARED,
  WT_STAT_CONN_REC_TIME_WINDOW_PAGES_PREPARED,
  WT_STAT_CONN_REC_TIME_WINDOW_PAGES_DURABLE_START_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_PAGES_START_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_PAGES_START_TXN,
  WT_STAT_CONN_REC_TIME_WINDOW_PAGES_DURABLE_STOP_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_PAGES_STOP_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_PAGES_STOP_TXN,
  WT_STAT_CONN_REC_PAGES_WITH_INTERNAL_DELTAS,
  WT_STAT_CONN_REC_PAGES_WITH_LEAF_DELTAS,
  WT_STAT_CONN_REC_TIME_WINDOW_PREPARED,
  WT_STAT_CONN_REC_TIME_WINDOW_DURABLE_START_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_START_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_START_TXN,
  WT_STAT_CONN_REC_TIME_WINDOW_DURABLE_STOP_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_STOP_TS,
  WT_STAT_CONN_REC_TIME_WINDOW_STOP_TXN,
  WT_STAT_CONN_REC_SPLIT_STASHED_BYTES,
  WT_STAT_CONN_REC_SPLIT_STASHED_OBJECTS,
  WT_STAT_CONN_REC_SKIP_WRITE,
  WT_STAT_CONN_SESSION_HS_VERIFY_BTREES_CHECKED,
  WT_STAT_CONN_SESSION_OPEN,
  WT_STAT_CONN_SESSION_QUERY_TS,
  WT_STAT_CONN_SESSION_TABLE_ALTER_FAIL,
  WT_STAT_CONN_SESSION_TABLE_ALTER_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_ALTER_TRIGGER_CHECKPOINT,
  WT_STAT_CONN_SESSION_TABLE_ALTER_SKIP,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_CONFLICTING_CHECKPOINT,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_DHANDLE_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_FAIL,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_FAIL_CACHE_PRESSURE,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_BYTES_REWRITE_INMEM,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_PASSES,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_EVICTION,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_RUNNING,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_SKIPPED,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_COMPACT_TIMEOUT,
  WT_STAT_CONN_SESSION_TABLE_CREATE_FAIL,
  WT_STAT_CONN_SESSION_TABLE_CREATE_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_CREATE_IMPORT_FAIL,
  WT_STAT_CONN_SESSION_TABLE_CREATE_IMPORT_REPAIR,
  WT_STAT_CONN_SESSION_TABLE_CREATE_IMPORT_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_DROP_DEFERRED_APPLIED,
  WT_STAT_CONN_SESSION_TABLE_DROP_DEFERRED,
  WT_STAT_CONN_SESSION_TABLE_DROP_FAIL,
  WT_STAT_CONN_SESSION_TABLE_DROP_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_PUBLISH_FAIL,
  WT_STAT_CONN_SESSION_TABLE_PUBLISH_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_SALVAGE_FAIL,
  WT_STAT_CONN_SESSION_TABLE_SALVAGE_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_TRUNCATE_FAIL,
  WT_STAT_CONN_SESSION_TABLE_TRUNCATE_SUCCESS,
  WT_STAT_CONN_SESSION_TABLE_VERIFY_FAIL,
  WT_STAT_CONN_SESSION_TABLE_VERIFY_HS_KEYS_CHECKED,
  WT_STAT_CONN_SESSION_TABLE_VERIFY_SUCCESS,
  WT_STAT_CONN_THREAD_FSYNC_ACTIVE,
  WT_STAT_CONN_THREAD_READ_ACTIVE,
  WT_STAT_CONN_THREAD_WRITE_ACTIVE,
  WT_STAT_CONN_APPLICATION_EVICT_CHECKPOINT_SNAPSHOT,
  WT_STAT_CONN_APPLICATION_CACHE_OPS,
  WT_STAT_CONN_APPLICATION_CACHE_INTERRUPTIBLE_OPS,
  WT_STAT_CONN_APPLICATION_CACHE_UNINTERRUPTIBLE_OPS,
  WT_STAT_CONN_APPLICATION_EVICT_SNAPSHOT_REFRESHED,
  WT_STAT_CONN_APPLICATION_CACHE_TIME,
  WT_STAT_CONN_APPLICATION_CACHE_INTERRUPTIBLE_TIME,
  WT_STAT_CONN_APPLICATION_CACHE_UNINTERRUPTIBLE_TIME,
  WT_STAT_CONN_TXN_RELEASE_BLOCKED,
  WT_STAT_CONN_DHANDLE_LOCK_BLOCKED,
  WT_STAT_CONN_PAGE_INDEX_SLOT_REF_BLOCKED,
  WT_STAT_CONN_PREPARED_TRANSITION_BLOCKED_PAGE,
  WT_STAT_CONN_PAGE_BUSY_BLOCKED,
  WT_STAT_CONN_PAGE_FORCIBLE_EVICT_BLOCKED,
  WT_STAT_CONN_PAGE_LOCKED_BLOCKED,
  WT_STAT_CONN_PAGE_READ_BLOCKED,
  WT_STAT_CONN_PAGE_SLEEP,
  WT_STAT_CONN_PAGE_DEL_ROLLBACK_BLOCKED,
  WT_STAT_CONN_CHILD_MODIFY_BLOCKED_PAGE,
  WT_STAT_CONN_PAGE_SPLIT_RESTART,
  WT_STAT_CONN_PAGE_READ_SKIP_DELETED,
  WT_STAT_CONN_TXN_PREPARED_UPDATES,
  WT_STAT_CONN_TXN_PREPARED_UPDATES_COMMITTED,
  WT_STAT_CONN_TXN_PREPARED_UPDATES_KEY_REPEATED,
  WT_STAT_CONN_TXN_PREPARED_UPDATES_ROLLEDBACK,
  WT_STAT_CONN_TXN_READ_RACE_PREPARE_COMMIT,
  WT_STAT_CONN_TXN_READ_OVERFLOW_REMOVE,
  WT_STAT_CONN_TXN_ROLLBACK_OLDEST_PINNED,
  WT_STAT_CONN_TXN_ROLLBACK_OLDEST_ID,
  WT_STAT_CONN_TXN_PREPARE,
  WT_STAT_CONN_TXN_PREPARE_COMMIT,
  WT_STAT_CONN_TXN_PREPARE_ACTIVE,
  WT_STAT_CONN_TXN_PREPARE_ROLLBACK,
  WT_STAT_CONN_TXN_QUERY_TS,
  WT_STAT_CONN_TXN_READ_RACE_PREPARE_UPDATE,
  WT_STAT_CONN_TXN_RTS_BTREES_APPLIED,
  WT_STAT_CONN_TXN_RTS,
  WT_STAT_CONN_TXN_RTS_SWEEP_HS_KEYS_DRYRUN,
  WT_STAT_CONN_TXN_RTS_HS_STOP_OLDER_THAN_NEWER_START,
  WT_STAT_CONN_TXN_RTS_INCONSISTENT_CKPT,
  WT_STAT_CONN_TXN_RTS_KEYS_REMOVED,
  WT_STAT_CONN_TXN_RTS_KEYS_RESTORED,
  WT_STAT_CONN_TXN_RTS_KEYS_REMOVED_DRYRUN,
  WT_STAT_CONN_TXN_RTS_KEYS_RESTORED_DRYRUN,
  WT_STAT_CONN_TXN_RTS_PAGES_VISITED,
  WT_STAT_CONN_TXN_RTS_PREPARED_FAST_TRUNCATE_DRYRUN,
  WT_STAT_CONN_TXN_RTS_HS_RESTORE_TOMBSTONES,
  WT_STAT_CONN_TXN_RTS_HS_RESTORE_UPDATES,
  WT_STAT_CONN_TXN_RTS_PREPARED_FAST_TRUNCATE,
  WT_STAT_CONN_TXN_RTS_BTREES_SKIPPED,
  WT_STAT_CONN_TXN_RTS_DELETE_RLE_SKIPPED,
  WT_STAT_CONN_TXN_RTS_STABLE_RLE_SKIPPED,
  WT_STAT_CONN_TXN_RTS_SWEEP_HS_KEYS,
  WT_STAT_CONN_TXN_RTS_HS_RESTORE_TOMBSTONES_DRYRUN,
  WT_STAT_CONN_TXN_RTS_TREE_WALK_SKIP_PAGES,
  WT_STAT_CONN_TXN_RTS_UPD_ABORTED,
  WT_STAT_CONN_TXN_RTS_HS_RESTORE_UPDATES_DRYRUN,
  WT_STAT_CONN_TXN_RTS_HS_REMOVED,
  WT_STAT_CONN_TXN_RTS_UPD_ABORTED_DRYRUN,
  WT_STAT_CONN_TXN_RTS_HS_REMOVED_DRYRUN,
  WT_STAT_CONN_TXN_SESSIONS_WALKED,
  WT_STAT_CONN_TXN_SET_TS,
  WT_STAT_CONN_TXN_SET_TS_DURABLE,
  WT_STAT_CONN_TXN_SET_TS_DURABLE_UPD,
  WT_STAT_CONN_TXN_SET_TS_FORCE,
  WT_STAT_CONN_TXN_SET_TS_OUT_OF_ORDER,
  WT_STAT_CONN_TXN_SET_TS_OLDEST,
  WT_STAT_CONN_TXN_SET_TS_OLDEST_UPD,
  WT_STAT_CONN_TXN_SET_TS_STABLE,
  WT_STAT_CONN_TXN_SET_TS_STABLE_DISAGG_EPOCH,
  WT_STAT_CONN_TXN_SET_TS_STABLE_DISAGG_EPOCH_UPD,
  WT_STAT_CONN_TXN_SET_TS_STABLE_UPD,
  WT_STAT_CONN_TXN_STEPDOWN_EPOCH_SET,
  WT_STAT_CONN_TXN_STEPDOWN_TS_SET,
  WT_STAT_CONN_TXN_BEGIN,
  WT_STAT_CONN_TXN_HS_CKPT_DURATION,
  WT_STAT_CONN_TXN_GLOBAL_CHECKPOINT_TIMESTAMP,
  WT_STAT_CONN_TXN_GLOBAL_DURABLE_TIMESTAMP,
  WT_STAT_CONN_TXN_GLOBAL_LAST_CHECKPOINT_SCHEMA_EPOCH,
  WT_STAT_CONN_TXN_GLOBAL_LAST_RUNNING_TIMESTAMP,
  WT_STAT_CONN_TXN_GLOBAL_NEWEST_TIMESTAMP,
  WT_STAT_CONN_TXN_GLOBAL_OLDEST_TIMESTAMP,
  WT_STAT_CONN_TXN_GLOBAL_PINNED_TIMESTAMP,
  WT_STAT_CONN_TXN_GLOBAL_STABLE_SCHEMA_EPOCH,
  WT_STAT_CONN_TXN_GLOBAL_STABLE_TIMESTAMP,
  WT_STAT_CONN_TXN_GLOBAL_VERSION_CURSOR_TIMESTAMP,
  WT_STAT_CONN_TXN_PINNED_READERS,
  WT_STAT_CONN_TXN_PINNED_RANGE,
  WT_STAT_CONN_TXN_PINNED_CHECKPOINT_RANGE,
  WT_STAT_CONN_TXN_PINNED_TIMESTAMP_LAG,
  WT_STAT_CONN_TXN_PINNED_TIMESTAMP_CHECKPOINT_LAG,
  WT_STAT_CONN_TXN_PINNED_TIMESTAMP_READER_LAG,
  WT_STAT_CONN_TXN_PINNED_TIMESTAMP_OLDEST,
  WT_STAT_CONN_TXN_TIMESTAMP_OLDEST_ACTIVE_READ,
  WT_STAT_CONN_TXN_ROLLBACK_TO_STABLE_RUNNING,
  WT_STAT_CONN_TXN_WALK_SESSIONS,
  WT_STAT_CONN_TXN_COMMIT,
  WT_STAT_CONN_TXN_ROLLBACK,
  WT_STAT_CONN_TXN_ROLLBACK_TOO_LARGE_FOR_CACHE,
  WT_STAT_CONN_TXN_TRUNCATE_DIRTY_CACHE_ROLLBACK,
  WT_STAT_CONN_TXN_UPDATE_CONFLICT,
  WT_STAT_CONN_TXN_ROLLBACK_STEPDOWN,
};

int
__wt_stat_connection_otel_keys(uint32_t otel_flag, const int **keysp, u_int *countp)
{
    switch (otel_flag) {
    case WT_STAT_OTEL_COUNTERS:
        *keysp = __stats_connection_otel_counters;
        *countp = WT_ELEMENTS(__stats_connection_otel_counters);
        break;
    case WT_STAT_OTEL_GAUGES:
        *keysp = __stats_connection_otel_gauges;
        *countp = WT_ELEMENTS(__stats_connection_otel_gauges);
        break;
    case WT_STAT_OTEL_HISTOGRAMS:
        *keysp = __stats_connection_otel_histograms;
        *countp = WT_ELEMENTS(__stats_connection_otel_histograms);
        break;
    case WT_STAT_OTEL_NONE:
        *keysp = __stats_connection_otel_none;
        *countp = WT_ELEMENTS(__stats_connection_otel_none);
        break;
    default:
        return (EINVAL);
    }
    return (0);
}

void
__wt_stat_connection_init_single(WT_CONNECTION_STATS *stats)
{
    memset(stats, 0, sizeof(*stats));
}

int
__wt_stat_connection_init(WT_SESSION_IMPL *session, WT_CONNECTION_IMPL *handle)
{
    int i;

    WT_RET(__wt_calloc(session, (size_t)WT_STAT_CONN_COUNTER_SLOTS, sizeof(*handle->stat_array),
      &handle->stat_array));

    for (i = 0; i < WT_STAT_CONN_COUNTER_SLOTS; ++i) {
        handle->stats[i] = &handle->stat_array[i];
        __wt_stat_connection_init_single(handle->stats[i]);
    }
    return (0);
}

void
__wt_stat_connection_discard(WT_SESSION_IMPL *session, WT_CONNECTION_IMPL *handle)
{
    __wt_free(session, handle->stat_array);
}

static void
__stat_connection_clear_counters(WT_CONNECTION_STATS *stats)
{
    stats->cache_bytes_read = 0;
    stats->cache_bytes_write = 0;
    stats->eviction_worker_evict_attempt = 0;
    stats->eviction_worker_evict_fail = 0;
    stats->eviction_get_ref_empty = 0;
    stats->eviction_app_attempt = 0;
    stats->eviction_app_fail = 0;
    stats->cache_read = 0;
    stats->cache_pages_requested = 0;
    stats->cursor_insert = 0;
    stats->disagg_step_up_ingest_drain_orphan_remove = 0;
    stats->layered_curs_blind_remove_follower = 0;
    stats->layered_curs_blind_remove_ingest_deleted = 0;
    stats->verify_block_addresses = 0;
    stats->verify_btrees = 0;
    stats->verify_bytes = 0;
    stats->verify_disagg_bm_time = 0;
    stats->verify_dsk_image_time = 0;
    stats->verify_dsk_images = 0;
    stats->verify_hs_keys = 0;
    stats->verify_hs_time = 0;
    stats->verify_keys = 0;
    stats->verify_overflow = 0;
    stats->verify_pages = 0;
    stats->verify_row_key_order_time = 0;
}

static void
__stat_connection_clear_gauges(WT_CONNECTION_STATS *stats)
{
    WT_UNUSED(stats);

    /* not clearing cache_bytes_inuse */
    /* not clearing eviction_empty_score */
    /* not clearing eviction_active_workers */
    /* not clearing eviction_stable_state_workers */
    /* not clearing cache_bytes_max */
    /* not clearing cache_pages_inuse */
    /* not clearing cache_bytes_dirty */
    /* not clearing checkpoint_time_recent */
    /* not clearing dh_conn_handle_count */
    /* not clearing disagg_schema_awaiting_checkpoint_oldest */
    /* not clearing disagg_schema_awaiting_publish_oldest */
    /* not clearing disagg_schema_awaiting_checkpoint */
    /* not clearing disagg_schema_awaiting_publish */
    /* not clearing verify_state */
}

static void
__stat_connection_clear_histograms(WT_CONNECTION_STATS *stats)
{
    stats->perf_hist_fsread_latency_lt2 = 0;
    stats->perf_hist_fsread_latency_lt5 = 0;
    stats->perf_hist_fsread_latency_lt10 = 0;
    stats->perf_hist_fsread_latency_lt50 = 0;
    stats->perf_hist_fsread_latency_lt100 = 0;
    stats->perf_hist_fsread_latency_lt250 = 0;
    stats->perf_hist_fsread_latency_lt500 = 0;
    stats->perf_hist_fsread_latency_lt1000 = 0;
    stats->perf_hist_fsread_latency_gt1000 = 0;
    stats->perf_hist_fsread_latency_total_msecs = 0;
}

static void
__stat_connection_clear_none(WT_CONNECTION_STATS *stats)
{
    stats->autocommit_readonly_retry = 0;
    stats->autocommit_update_retry = 0;
    stats->background_compact_fail = 0;
    stats->background_compact_fail_cache_pressure = 0;
    stats->background_compact_interrupted = 0;
    stats->background_compact_ema = 0;
    stats->background_compact_bytes_recovered = 0;
    stats->background_compact_running = 0;
    stats->background_compact_skipped_exclude = 0;
    stats->background_compact_skipped_small_file = 0;
    stats->background_compact_skipped = 0;
    stats->background_compact_skipped_unsuccessful = 0;
    stats->background_compact_skipped_no_such_file = 0;
    stats->background_compact_skipped_missing_permissions = 0;
    stats->background_compact_sleep_cache_pressure = 0;
    stats->background_compact_success = 0;
    stats->background_compact_timeout = 0;
    stats->background_compact_files_tracked = 0;
    /* not clearing backup_cursor_open */
    /* not clearing backup_dup_open */
    stats->backup_granularity = 0;
    stats->backup_bits_clr = 0;
    /* not clearing backup_incremental */
    /* not clearing backup_start */
    stats->backup_blocks = 0;
    stats->backup_blocks_compressed = 0;
    stats->backup_blocks_uncompressed = 0;
    stats->disagg_block_hs_byte_read = 0;
    stats->disagg_block_hs_byte_write = 0;
    stats->disagg_block_get = 0;
    stats->disagg_block_get_cold = 0;
    stats->disagg_block_hs_get = 0;
    stats->disagg_block_plh_put_failed = 0;
    stats->disagg_block_page_discard = 0;
    stats->disagg_block_put = 0;
    stats->disagg_block_put_cold = 0;
    stats->disagg_block_hs_put = 0;
    stats->disagg_block_read_ahead_frontier = 0;
    stats->block_preload = 0;
    stats->block_read = 0;
    stats->block_write = 0;
    stats->block_byte_read = 0;
    stats->block_byte_read_intl = 0;
    stats->block_byte_read_intl_disk = 0;
    stats->block_byte_read_leaf = 0;
    stats->block_byte_read_leaf_disk = 0;
    stats->block_byte_read_mmap = 0;
    stats->block_byte_read_syscall = 0;
    stats->block_byte_write_saved_delta_intl = 0;
    stats->block_byte_write_saved_delta_leaf = 0;
    stats->block_byte_write = 0;
    stats->block_byte_write_compact = 0;
    stats->block_byte_write_checkpoint = 0;
    stats->block_byte_write_intl_disk = 0;
    stats->block_byte_write_intl = 0;
    stats->block_byte_write_leaf_disk = 0;
    stats->block_byte_write_leaf = 0;
    stats->block_byte_write_mmap = 0;
    stats->block_byte_write_syscall = 0;
    stats->block_first_srch_searches = 0;
    stats->block_first_srch_buckets = 0;
    stats->block_map_read = 0;
    stats->block_byte_map_read = 0;
    stats->block_byte_write_intl_delta_lt20 = 0;
    stats->block_byte_write_intl_delta_lt40 = 0;
    stats->block_byte_write_intl_delta_lt60 = 0;
    stats->block_byte_write_intl_delta_lt80 = 0;
    stats->block_byte_write_intl_delta_lt100 = 0;
    stats->block_byte_write_intl_delta_gt100 = 0;
    stats->block_byte_write_leaf_delta_lt20 = 0;
    stats->block_byte_write_leaf_delta_lt40 = 0;
    stats->block_byte_write_leaf_delta_lt60 = 0;
    stats->block_byte_write_leaf_delta_lt80 = 0;
    stats->block_byte_write_leaf_delta_lt100 = 0;
    stats->block_byte_write_leaf_delta_gt100 = 0;
    stats->block_remap_file_resize = 0;
    stats->block_remap_file_write = 0;
    /* not clearing block_first_srch_walk_time */
    stats->eviction_app_bounded_wait_exceeded = 0;
    stats->eviction_interrupted_by_app = 0;
    stats->eviction_page_locked_interrupted = 0;
    stats->eviction_app_time = 0;
    stats->cache_eviction_app_threads_fill_ratio_lt_25 = 0;
    stats->cache_eviction_app_threads_fill_ratio_25_50 = 0;
    stats->cache_eviction_app_threads_fill_ratio_50_75 = 0;
    stats->cache_eviction_app_threads_fill_ratio_gt_75 = 0;
    stats->cache_eviction_app_threads_skip_updates_dirty_page = 0;
    stats->cache_read_app_count = 0;
    stats->cache_read_app_time = 0;
    stats->cache_write_app_count = 0;
    stats->cache_write_app_time = 0;
    /* not clearing cache_bytes_updates */
    /* not clearing cache_bytes_updates_ingest */
    /* not clearing cache_bytes_updates_stable */
    /* not clearing cache_bytes_image */
    /* not clearing cache_bytes_image_ingest */
    /* not clearing cache_bytes_image_stable */
    /* not clearing cache_bytes_hs */
    /* not clearing cache_bytes_dirty_total */
    /* not clearing cache_bytes_other */
    /* not clearing cache_scrub_image_bytes */
    stats->cache_read_trimmed_bytes = 0;
    /* not clearing cache_tolerance_level */
    stats->cache_eviction_blocked_checkpoint = 0;
    stats->cache_eviction_blocked_checkpoint_hs = 0;
    stats->cache_write_restore_scrub_skipped_dirty = 0;
    /* not clearing cache_bytes_hs_dirty */
    stats->cache_eviction_blocked_disagg_dirty_internal_page = 0;
    stats->eviction_disagg_publish_cleared = 0;
    stats->eviction_server_evict_attempt = 0;
    stats->eviction_server_evict_fail = 0;
    stats->eviction_get_ref_empty2 = 0;
    /* not clearing eviction_aggressive_set */
    stats->cache_eviction_blocked_no_ts_checkpoint_race_1 = 0;
    stats->cache_eviction_blocked_no_ts_checkpoint_race_2 = 0;
    stats->cache_eviction_blocked_no_ts_checkpoint_race_3 = 0;
    stats->cache_eviction_blocked_no_ts_checkpoint_race_4 = 0;
    stats->cache_eviction_blocked_remove_hs_race_with_checkpoint = 0;
    stats->cache_eviction_blocked_no_progress = 0;
    stats->eviction_walk_passes = 0;
    stats->eviction_queue_empty = 0;
    stats->eviction_queue_not_empty = 0;
    /* not clearing eviction_dhandle_complete_walk */
    stats->eviction_server_push_pages_failed_when_flaging = 0;
    stats->eviction_server_pages_queued_ahead_of_checkpoint = 0;
    stats->eviction_server_refill_end_lap_complete = 0;
    stats->eviction_server_refill_end_interrupted = 0;
    stats->eviction_server_refill_end_shutdown = 0;
    stats->eviction_server_refill_end_filled = 0;
    stats->eviction_server_skip_intl_page_non_aggressive = 0;
    stats->eviction_server_skip_pages_already_in_urgent_queue = 0;
    stats->cache_eviction_blocked_prefetched = 0;
    stats->eviction_root_pages_skipped = 0;
    stats->eviction_server_skip_trees_read_only = 0;
    stats->eviction_server_skip_history_store_pages_with_updates_during_checkpoint = 0;
    stats->eviction_server_skip_dirty_pages_during_checkpoint = 0;
    stats->eviction_server_skip_disagg_trees_checkpointed = 0;
    stats->eviction_server_skip_ingest_trees = 0;
    stats->eviction_server_skip_intl_page_with_active_child = 0;
    stats->eviction_server_skip_metatdata_with_history = 0;
    stats->eviction_server_skip_stale_disagg_pages = 0;
    stats->eviction_server_skip_pages_checkpoint_timestamp = 0;
    stats->eviction_server_skip_pages_last_running = 0;
    stats->eviction_server_skip_pages_prune_timestamp = 0;
    stats->eviction_server_skip_pages_prune_timestamp_not_move = 0;
    stats->eviction_server_skip_pages_retry = 0;
    stats->eviction_server_skip_unwanted_pages = 0;
    stats->eviction_server_skip_pages_restored_unchanged = 0;
    stats->eviction_server_skip_trees_walk_complete = 0;
    stats->eviction_server_skip_stable_trees = 0;
    stats->eviction_server_skip_unwanted_tree = 0;
    stats->eviction_server_skip_unwanted_tree_early = 0;
    stats->eviction_server_skip_trees_too_many_active_walks = 0;
    stats->eviction_server_skip_checkpointing_trees = 0;
    stats->eviction_server_skip_trees_stick_in_cache = 0;
    stats->eviction_server_skip_trees_eviction_disabled = 0;
    stats->eviction_server_skip_trees_not_useful_before = 0;
    stats->eviction_server_slept = 0;
    stats->eviction_server_pass_time = 0;
    stats->eviction_server_refill_time = 0;
    stats->eviction_server_slept_time = 0;
    stats->eviction_server_oldest_id_time = 0;
    stats->eviction_server_refill_handle_lock_time = 0;
    stats->eviction_server_refill_tree_walk_time = 0;
    stats->eviction_slow = 0;
    stats->eviction_walk_leaf_notfound = 0;
    stats->eviction_server_walk_one_page_target_unproductive = 0;
    stats->eviction_server_walk_dominating_cache = 0;
    stats->eviction_server_walk_dominating_cache_unproductive = 0;
    /* not clearing eviction_state */
    stats->eviction_threshold_cache_full_target = 0;
    stats->eviction_threshold_cache_full_trigger = 0;
    stats->eviction_threshold_dirty_target = 0;
    stats->eviction_threshold_dirty_trigger = 0;
    stats->eviction_threshold_updates_target = 0;
    stats->eviction_threshold_updates_trigger = 0;
    stats->eviction_walk_sleeps = 0;
    stats->cache_eviction_pages_queued_updates = 0;
    stats->cache_eviction_pages_queued_clean = 0;
    stats->cache_eviction_pages_queued_dirty = 0;
    stats->cache_eviction_pages_seen_updates = 0;
    stats->cache_eviction_pages_seen_clean = 0;
    stats->cache_eviction_pages_seen_dirty = 0;
    stats->npos_evict_walk_max = 0;
    stats->eviction_restored_pos = 0;
    stats->eviction_restored_pos_differ = 0;
    stats->cache_eviction_target_page_lt10 = 0;
    stats->cache_eviction_target_page_lt32 = 0;
    stats->cache_eviction_target_page_ge128 = 0;
    stats->cache_eviction_target_page_lt64 = 0;
    stats->cache_eviction_target_page_lt128 = 0;
    stats->cache_eviction_target_page_reduced = 0;
    stats->eviction_target_strategy_clean = 0;
    stats->eviction_target_strategy_dirty = 0;
    stats->eviction_target_strategy_updates = 0;
    stats->eviction_walks_abandoned = 0;
    stats->eviction_walks_stopped = 0;
    stats->eviction_walks_gave_up_no_targets = 0;
    stats->eviction_walks_gave_up_ratio = 0;
    stats->eviction_walk_random_returns_null_position = 0;
    stats->eviction_walks_ended = 0;
    stats->eviction_walk_restart = 0;
    stats->eviction_walk_from_root = 0;
    stats->eviction_walk_saved_pos = 0;
    stats->eviction_ckpt_snapshot_declined = 0;
    /* not clearing eviction_walks_active */
    stats->eviction_walks_started = 0;
    stats->eviction_force_no_retry = 0;
    stats->eviction_force_hs_fail = 0;
    stats->eviction_force_hs = 0;
    stats->eviction_force_hs_success = 0;
    stats->eviction_force_ingest_success = 0;
    stats->eviction_force_clean = 0;
    stats->eviction_force_dirty = 0;
    stats->eviction_force_long_update_list = 0;
    stats->eviction_force_delete = 0;
    stats->eviction_force_ingest_fail = 0;
    stats->eviction_force = 0;
    stats->eviction_force_fail = 0;
    stats->cache_eviction_blocked_prune_timestamp = 0;
    stats->cache_eviction_blocked_hazard = 0;
    stats->cache_hazard_checks = 0;
    stats->cache_hazard_walks = 0;
    stats->cache_hazard_max = 0;
    stats->cache_eviction_hs_cursor_not_cached = 0;
    stats->cache_hs_insert = 0;
    stats->cache_hs_insert_restart = 0;
    stats->cache_hs_key_processed = 0;
    /* not clearing cache_hs_ondisk_max */
    /* not clearing cache_hs_ondisk */
    stats->cache_hs_read = 0;
    stats->cache_hs_read_miss = 0;
    stats->cache_hs_read_squash = 0;
    stats->cache_hs_order_lose_durable_timestamp = 0;
    stats->cache_hs_key_truncate_rts_unstable = 0;
    stats->cache_hs_key_truncate_rts = 0;
    stats->cache_hs_btree_truncate = 0;
    stats->cache_hs_key_truncate = 0;
    stats->cache_hs_order_remove = 0;
    stats->cache_hs_key_truncate_onpage_removal = 0;
    stats->cache_hs_btree_truncate_dryrun = 0;
    stats->cache_hs_key_truncate_rts_unstable_dryrun = 0;
    stats->cache_hs_key_truncate_rts_dryrun = 0;
    stats->cache_hs_update_processed = 0;
    stats->cache_hs_order_reinsert = 0;
    stats->cache_hs_write_squash = 0;
    stats->cache_inmem_splittable = 0;
    stats->cache_inmem_split = 0;
    stats->cache_inmem_split_ingest = 0;
    stats->eviction_ingest_success = 0;
    stats->cache_eviction_blocked_internal_page_split = 0;
    stats->cache_eviction_internal = 0;
    stats->eviction_internal_pages_queued = 0;
    stats->cache_read_internal = 0;
    stats->eviction_internal_pages_seen = 0;
    stats->eviction_internal_pages_already_queued = 0;
    stats->cache_eviction_split_internal = 0;
    /* not clearing cache_pages_inuse_leaf */
    stats->cache_read_leaf = 0;
    stats->cache_eviction_split_leaf = 0;
    stats->cache_eviction_random_sample_inmem_root = 0;
    /* not clearing eviction_maximum_clean_page_size_per_checkpoint */
    /* not clearing eviction_maximum_dirty_page_size_per_checkpoint */
    /* not clearing eviction_maximum_unvisited_gen_gap */
    /* not clearing eviction_maximum_unvisited_gen_gap_per_checkpoint */
    /* not clearing eviction_maximum_visited_gen_gap */
    /* not clearing eviction_maximum_visited_gen_gap_per_checkpoint */
    /* not clearing eviction_maximum_milliseconds */
    /* not clearing eviction_maximum_milliseconds_per_checkpoint */
    /* not clearing eviction_maximum_attempts_to_queue_page */
    /* not clearing eviction_maximum_attempts_to_evict_page */
    /* not clearing eviction_maximum_updates_page_size_per_checkpoint */
    stats->eviction_app_dirty_attempt = 0;
    stats->eviction_app_dirty_fail = 0;
    stats->cache_eviction_dirty = 0;
    stats->cache_eviction_blocked_multi_block_reconciliation_during_checkpoint = 0;
    stats->npos_read_walk_max = 0;
    stats->cache_read_internal_delta = 0;
    stats->cache_read_leaf_delta = 0;
    stats->cache_eviction_trigger_dirty_reached = 0;
    stats->cache_eviction_trigger_reached = 0;
    stats->cache_eviction_trigger_updates_reached = 0;
    stats->cache_cas_btree_max_lsn_race = 0;
    stats->cache_obsolete_updates_removed = 0;
    stats->eviction_timed_out_ops = 0;
    stats->cache_eviction_blocked_overflow_keys = 0;
    stats->cache_read_overflow = 0;
    stats->cache_eviction_blocked_materialization = 0;
    stats->cache_eviction_blocked_disagg_next_checkpoint = 0;
    stats->cache_eviction_deepen = 0;
    stats->cache_write_hs = 0;
    stats->eviction_pages_remaining_in_queue = 0;
    /* not clearing eviction_consider_prefetch */
    /* not clearing cache_pages_inuse_ingest */
    /* not clearing cache_pages_inuse_stable */
    /* not clearing cache_truncate_txn_uncommitted_bytes */
    stats->cache_eviction_dirty_obsolete_tw = 0;
    stats->cache_eviction_ahead_of_last_materialized_lsn = 0;
    stats->eviction_pages_in_parallel_with_checkpoint = 0;
    stats->eviction_pages_ordinary_queued = 0;
    stats->eviction_pages_queued_post_lru = 0;
    stats->eviction_pages_queued_urgent = 0;
    stats->eviction_pages_queued_oldest = 0;
    stats->eviction_pages_queued_urgent_hs_dirty = 0;
    stats->cache_read_deleted = 0;
    stats->cache_read_deleted_prepared = 0;
    stats->cache_read_checkpoint = 0;
    stats->cache_read_trimmed = 0;
    stats->eviction_clear_ordinary = 0;
    stats->cache_pages_prefetch = 0;
    stats->cache_pages_requested_internal = 0;
    stats->cache_pages_requested_leaf = 0;
    stats->cache_pages_requested_hs = 0;
    stats->cache_eviction_pages_seen = 0;
    stats->eviction_pages_already_queued = 0;
    stats->eviction_fail = 0;
    stats->eviction_fail_active_children_on_an_internal_page = 0;
    stats->eviction_fail_in_reconciliation = 0;
    stats->eviction_fail_checkpoint_no_ts = 0;
    stats->eviction_fail_ingest = 0;
    stats->eviction_walk = 0;
    /* not clearing cache_scrub_image_pages */
    stats->cache_eviction_multiblock_checkpoint_flagged = 0;
    stats->cache_eviction_multiblock_split_re_reconciled = 0;
    stats->cache_write = 0;
    stats->cache_write_restore_scrub_checkpoint = 0;
    stats->cache_write_restore_invisible = 0;
    stats->cache_write_restore_scrub = 0;
    /* not clearing cache_top_dirty_pct */
    /* not clearing cache_top5_dirty_pct */
    /* not clearing cache_top_updates_pct */
    /* not clearing cache_top5_updates_pct */
    /* not clearing cache_top_inuse_pct */
    /* not clearing cache_top5_inuse_pct */
    /* not clearing cache_overhead */
    stats->cache_eviction_blocked_precise_checkpoint = 0;
    stats->cache_evict_split_failed_lock = 0;
    stats->cache_eviction_blocked_recently_modified = 0;
    stats->cache_scrub_restore = 0;
    stats->cache_reverse_splits = 0;
    stats->cache_reverse_splits_skipped_vlcs = 0;
    stats->cache_shared_dsk_lock_contention = 0;
    /* not clearing cache_shared_dsk_bytes_duplicate */
    /* not clearing cache_shared_dsk_hash_size */
    stats->cache_shared_dsk_hit = 0;
    stats->cache_shared_dsk_miss = 0;
    stats->cache_eviction_hs_shared_cursor_not_cached = 0;
    stats->cache_read_delta_updates = 0;
    stats->cache_read_restored_tombstone_bytes = 0;
    stats->cache_hs_insert_full_update = 0;
    stats->cache_hs_insert_reverse_modify = 0;
    stats->eviction_refill_waiters = 0;
    stats->eviction_worker_lock_wait_time = 0;
    /* not clearing eviction_reentry_hs_eviction_milliseconds */
    /* not clearing cache_bytes_internal */
    /* not clearing cache_bytes_internal_ingest */
    /* not clearing cache_bytes_internal_stable */
    /* not clearing cache_bytes_leaf */
    /* not clearing cache_bytes_leaf_ingest */
    /* not clearing cache_bytes_leaf_stable */
    /* not clearing cache_bytes_dirty_ingest */
    /* not clearing cache_bytes_dirty_stable */
    /* not clearing cache_bytes_dirty_internal */
    /* not clearing cache_bytes_dirty_internal_ingest */
    /* not clearing cache_bytes_dirty_internal_stable */
    /* not clearing cache_bytes_dirty_leaf */
    /* not clearing cache_bytes_dirty_leaf_ingest */
    /* not clearing cache_bytes_dirty_leaf_stable */
    /* not clearing cache_pages_dirty */
    /* not clearing cache_pages_dirty_ingest */
    /* not clearing cache_pages_dirty_stable */
    /* not clearing cache_trees_16mb_256mb */
    /* not clearing cache_trees_1mb_16mb */
    /* not clearing cache_trees_ge_256mb */
    /* not clearing cache_trees_dirty_leaf */
    /* not clearing cache_trees_lt_1mb */
    /* not clearing cache_trees_no_leaf */
    stats->cache_eviction_blocked_uncommitted_truncate = 0;
    stats->cache_eviction_clean = 0;
    /* not clearing cache_bytes_hs_updates */
    /* not clearing cache_updates_txn_uncommitted_bytes */
    /* not clearing cache_updates_txn_uncommitted_count */
    stats->fsync_all_fh_total = 0;
    stats->fsync_all_fh = 0;
    /* not clearing fsync_all_time */
    stats->capacity_bytes_read = 0;
    stats->capacity_bytes_ckpt = 0;
    stats->capacity_bytes_evict = 0;
    stats->capacity_bytes_log = 0;
    stats->capacity_bytes_written = 0;
    stats->capacity_threshold = 0;
    stats->capacity_time_total = 0;
    stats->capacity_time_ckpt = 0;
    stats->capacity_time_evict = 0;
    stats->capacity_time_log = 0;
    stats->capacity_time_read = 0;
    stats->checkpoint_cleanup_thread_start = 0;
    stats->checkpoint_cleanup_thread_stop = 0;
    stats->checkpoint_cleanup_pages_deleted_not_visible_all = 0;
    /* not clearing checkpoint_cleanup_duration */
    stats->checkpoint_cleanup_handle_processed = 0;
    stats->checkpoint_cleanup_inmem_pages_visited = 0;
    stats->checkpoint_cleanup_pages_evict = 0;
    stats->checkpoint_cleanup_pages_obsolete_tw = 0;
    stats->checkpoint_cleanup_pages_read_reclaim_space = 0;
    stats->checkpoint_cleanup_pages_read_obsolete_tw = 0;
    stats->checkpoint_cleanup_pages_removed = 0;
    stats->checkpoint_cleanup_pages_walk_skipped = 0;
    stats->checkpoint_cleanup_pages_visited = 0;
    stats->checkpoint_cleanup_success = 0;
    stats->checkpoint_snapshot_acquired = 0;
    stats->checkpoint_skipped = 0;
    stats->checkpoint_fsync_post = 0;
    /* not clearing checkpoint_fsync_post_duration */
    /* not clearing checkpoint_generation */
    /* not clearing checkpoint_time_max */
    /* not clearing checkpoint_disagg_metadata_apply */
    /* not clearing checkpoint_disagg_metadata_unstable */
    /* not clearing checkpoint_time_min */
    /* not clearing checkpoint_handle_drop_duration */
    /* not clearing checkpoint_handle_duration */
    /* not clearing checkpoint_handle_apply_duration */
    /* not clearing checkpoint_handle_skip_duration */
    /* not clearing checkpoint_handle_lock_duration */
    stats->checkpoint_handle_applied = 0;
    stats->checkpoint_handle_dropped = 0;
    stats->checkpoint_handle_locked = 0;
    stats->checkpoint_handle_skipped = 0;
    stats->checkpoint_handle_walked = 0;
    stats->checkpoint_pages_reconciled_bytes = 0;
    stats->checkpoints_api = 0;
    stats->checkpoints_compact = 0;
    stats->checkpoint_sync = 0;
    stats->checkpoint_presync = 0;
    stats->checkpoint_hs_pages_reconciled = 0;
    stats->checkpoint_hs_pages_skipped_new_dirty = 0;
    stats->checkpoint_pages_visited_internal = 0;
    stats->checkpoint_pages_visited_leaf = 0;
    stats->checkpoint_pages_reconciled = 0;
    stats->checkpoint_parallel_pages_reconciled = 0;
    stats->checkpoint_pages_reconciliation_skipped_evict_snapshot = 0;
    /* not clearing checkpoint_prep_running */
    /* not clearing checkpoint_prep_max */
    /* not clearing checkpoint_prep_min */
    /* not clearing checkpoint_prep_recent */
    /* not clearing checkpoint_prep_total */
    /* not clearing checkpoint_state */
    /* not clearing checkpoint_scrub_target */
    /* not clearing checkpoint_scrub_max */
    /* not clearing checkpoint_scrub_min */
    /* not clearing checkpoint_scrub_recent */
    /* not clearing checkpoint_scrub_total */
    /* not clearing checkpoint_disagg_metadata_drain_time */
    /* not clearing checkpoint_stepdown_time_max */
    /* not clearing checkpoint_stepdown_time_min */
    /* not clearing checkpoint_stepdown_time_recent */
    /* not clearing checkpoint_stepdown_time_total */
    /* not clearing checkpoint_stop_stress_active */
    /* not clearing checkpoint_sync_rec_pct */
    stats->checkpoint_tree_duration = 0;
    /* not clearing checkpoint_parallel_wait_time */
    /* not clearing checkpoint_walk_time */
    stats->checkpoints_total_failed = 0;
    stats->checkpoints_total_succeed = 0;
    /* not clearing checkpoint_time_total */
    stats->checkpoint_rec_stable_write = 0;
    stats->checkpoint_wait_reduce_dirty = 0;
    stats->cond_auto_wait_reset = 0;
    stats->cond_auto_wait = 0;
    stats->cond_auto_wait_skipped = 0;
    /* not clearing btree_open */
    stats->cond_signal_n_signals = 0;
    stats->cond_signal_n_broadcast = 0;
    stats->time_travel = 0;
    /* not clearing file_open */
    /* not clearing buckets_dh */
    /* not clearing buckets */
    stats->memory_allocation = 0;
    stats->memory_free = 0;
    stats->memory_grow = 0;
    stats->no_session_sweep_5min = 0;
    stats->no_session_sweep_60min = 0;
    stats->cond_wait = 0;
    stats->rwlock_read = 0;
    stats->rwlock_write = 0;
    stats->fsync_io = 0;
    stats->read_io = 0;
    stats->write_io = 0;
    stats->cursor_tree_walk_del_leaf_page_skip = 0;
    stats->cursor_next_skip_total = 0;
    stats->cursor_prev_skip_total = 0;
    stats->cursor_skip_hs_cur_position = 0;
    stats->cursor_tree_walk_read_only_del_internal_page_skip = 0;
    stats->cursor_tree_walk_inmem_del_page_skip = 0;
    stats->cursor_tree_walk_ondisk_del_internal_page_skip = 0;
    stats->cursor_tree_walk_ondisk_del_page_skip = 0;
    stats->cursor_search_near_prefix_fast_paths = 0;
    stats->cursor_tree_walk_skip_lock_contended = 0;
    stats->cursor_reposition_failed = 0;
    stats->cursor_reposition = 0;
    /* not clearing cursor_bulk_count */
    /* not clearing cursor_cached_count */
    stats->cursor_bound_error = 0;
    stats->cursor_bounds_reset = 0;
    stats->cursor_bounds_comparisons = 0;
    stats->cursor_bounds_next_unpositioned = 0;
    stats->cursor_bounds_next_early_exit = 0;
    stats->cursor_bounds_prev_unpositioned = 0;
    stats->cursor_bounds_prev_early_exit = 0;
    stats->cursor_bounds_search_early_exit = 0;
    stats->cursor_bounds_search_near_repositioned_cursor = 0;
    stats->cursor_insert_bulk = 0;
    stats->cursor_cache_error = 0;
    stats->cursor_cache = 0;
    stats->cursor_close_error = 0;
    stats->cursor_compare_error = 0;
    stats->cursor_create = 0;
    stats->cursor_equals_error = 0;
    stats->cursor_get_key_error = 0;
    stats->cursor_get_value_error = 0;
    stats->cursor_insert_error = 0;
    stats->cursor_insert_bytes = 0;
    stats->cursor_largest_key_error = 0;
    stats->cursor_modify = 0;
    stats->cursor_modify_error = 0;
    stats->cursor_modify_bytes = 0;
    stats->cursor_modify_bytes_touch = 0;
    stats->cursor_next = 0;
    stats->cursor_next_error = 0;
    stats->cursor_next_hs_tombstone = 0;
    stats->cursor_next_skip_lt_100 = 0;
    stats->cursor_next_skip_ge_100 = 0;
    stats->cursor_next_random_error = 0;
    stats->cursor_next_raw_kv_batch = 0;
    stats->cursor_next_raw_kv_batch_error = 0;
    stats->cursor_restart = 0;
    stats->cursor_prev = 0;
    stats->cursor_prev_error = 0;
    stats->cursor_prev_hs_tombstone = 0;
    stats->cursor_prev_skip_ge_100 = 0;
    stats->cursor_prev_skip_lt_100 = 0;
    stats->cursor_reconfigure_error = 0;
    stats->cursor_remove = 0;
    stats->cursor_remove_error = 0;
    stats->cursor_remove_bytes = 0;
    stats->cursor_reopen_error = 0;
    stats->cursor_reserve = 0;
    stats->cursor_reserve_error = 0;
    stats->cursor_reset = 0;
    stats->cursor_reset_error = 0;
    stats->cursor_search = 0;
    stats->cursor_search_error = 0;
    stats->cursor_search_hs = 0;
    stats->cursor_search_near = 0;
    stats->cursor_search_near_error = 0;
    stats->cursor_sweep_buckets = 0;
    stats->cursor_sweep_closed = 0;
    stats->cursor_sweep_examined = 0;
    stats->cursor_sweep = 0;
    stats->cursor_truncate = 0;
    stats->cursor_truncate_keys_deleted = 0;
    stats->cursor_update = 0;
    stats->cursor_update_error = 0;
    stats->cursor_update_bytes = 0;
    stats->cursor_update_bytes_changed = 0;
    stats->cursor_write_exceeds_disagg_page_limit = 0;
    stats->cursor_reopen = 0;
    stats->cursor_next_raw_kv_batch_allocations = 0;
    stats->cursor_next_raw_kv_batch_requested = 0;
    stats->cursor_next_raw_kv_batch_result = 0;
    /* not clearing cursor_open_count */
    /* not clearing cursor_open_time_user_usecs */
    /* not clearing cursor_open_time_internal_usecs */
    stats->cursor_truncate_fast_delete_fallback_in_memory = 0;
    stats->cursor_truncate_fast_delete_fallback_pages = 0;
    stats->cursor_truncate_fast_delete_pages = 0;
    stats->cursor_truncate_fast_delete_pages_skipped_already_deleted = 0;
    stats->cursor_truncate_internal_bytes_dirtied = 0;
    stats->cursor_truncate_internal_pages_dirtied = 0;
    /* not clearing dh_conn_handle_layered_count */
    /* not clearing dh_conn_handle_table_count */
    /* not clearing dh_conn_handle_btree_count */
    /* not clearing dh_conn_handle_checkpoint_count */
    /* not clearing dh_conn_handle_size */
    stats->dh_sweep_ref = 0;
    stats->dh_sweep_dead_close = 0;
    stats->dh_sweep_remove = 0;
    stats->dh_sweep_expired_close = 0;
    stats->dh_sweep_ingest_close = 0;
    stats->dh_sweep_tod = 0;
    stats->dh_sweeps = 0;
    stats->dh_sweep_skip_ckpt = 0;
    stats->dh_session_handles = 0;
    stats->dh_session_sweeps = 0;
    stats->disagg_abandon_checkpoint_failed = 0;
    stats->disagg_abandon_checkpoint_succeed = 0;
    stats->disagg_apply_checkpoint_meta_time = 0;
    /* not clearing disagg_checkpoint_storage_compatible_version */
    /* not clearing disagg_checkpoint_binary_compatible_version */
    /* not clearing disagg_checkpoint_storage_version */
    /* not clearing disagg_checkpoint_binary_version */
    stats->disagg_checkpoint_defer = 0;
    stats->disagg_victim_cache_cold_not_cached = 0;
    stats->disagg_conn_reconfig = 0;
    stats->disagg_database_size = 0;
    stats->disagg_drop_refused_unpublished_data = 0;
    stats->disagg_pick_up_file_meta_updated = 0;
    stats->disagg_victim_cache_put_failures = 0;
    stats->disagg_ingest_create_on_open = 0;
    stats->disagg_ingest_stable_tombstone_stripped = 0;
    /* not clearing disagg_victim_cache_put_time_max */
    /* not clearing disagg_checkpoint_meta_lsn */
    /* not clearing disagg_checkpoint_delivered_lsn */
    stats->disagg_pick_up_file_meta_inserted = 0;
    stats->disagg_victim_cache_puts = 0;
    stats->disagg_victim_cache_app_thread_puts = 0;
    stats->disagg_pick_up_checkpoint_time = 0;
    stats->disagg_pick_up_checkpoint_time_startup = 0;
    stats->disagg_role_leader = 0;
    stats->disagg_snapshot_rebuild = 0;
    /* not clearing disagg_stable_tombstone_encoding */
    /* not clearing disagg_step_down_in_progress */
    stats->disagg_step_down_time = 0;
    stats->disagg_step_down_attempted = 0;
    stats->disagg_step_down_completed = 0;
    stats->disagg_step_up_checkpoint_restart_time = 0;
    stats->disagg_step_up_deferred_pickup_retries = 0;
    stats->disagg_step_up_deferred_pickup_retry_time = 0;
    /* not clearing disagg_step_up_in_progress */
    stats->disagg_step_up_clear_ingest_retry = 0;
    stats->disagg_step_up_ingest_drain_bytes = 0;
    stats->disagg_step_up_ingest_drain_time = 0;
    stats->disagg_step_up_ingest_tables_drained = 0;
    stats->disagg_step_up_missing_stable_create_time = 0;
    stats->disagg_step_up_missing_stable_tables_created = 0;
    stats->disagg_step_up_time = 0;
    stats->disagg_step_down_window_creates = 0;
    stats->disagg_victim_cache_app_thread_put_time = 0;
    stats->disagg_victim_cache_put_time = 0;
    stats->disagg_ingest_create_on_open_time = 0;
    /* not clearing disagg_checkpoint_defer_adopt_wait */
    stats->disagg_schema_canceled = 0;
    stats->layered_curs_insert = 0;
    stats->layered_curs_modify = 0;
    stats->layered_curs_next = 0;
    stats->layered_curs_next_ingest = 0;
    stats->layered_curs_next_stable = 0;
    stats->layered_curs_open_stable = 0;
    stats->layered_curs_prev = 0;
    stats->layered_curs_prev_ingest = 0;
    stats->layered_curs_prev_stable = 0;
    stats->layered_curs_remove = 0;
    stats->layered_curs_reopen_stable = 0;
    stats->layered_curs_search_near = 0;
    stats->layered_curs_search_near_ingest = 0;
    stats->layered_curs_search_near_stable = 0;
    stats->layered_curs_search = 0;
    stats->layered_curs_search_ingest = 0;
    stats->layered_curs_search_stable = 0;
    stats->layered_curs_open_stable_ckpt_pickup_race = 0;
    stats->layered_curs_open_stable_refused = 0;
    stats->layered_curs_open_stable_stepdown_race = 0;
    stats->layered_curs_update = 0;
    stats->layered_curs_restore_walk = 0;
    stats->layered_stable_live_open_refused = 0;
    stats->layered_curs_stable_value_tombstone_prefix = 0;
    stats->layered_curs_stable_value_tombstone_suffix = 0;
    stats->layered_curs_stable_value_tombstone = 0;
    stats->layered_curs_stable_value_tombstone_x3 = 0;
    stats->layered_table_manager_checkpoints = 0;
    stats->layered_table_manager_checkpoints_disagg_pick_up_failed = 0;
    stats->layered_table_manager_checkpoints_disagg_pick_up_succeed = 0;
    stats->layered_truncate_ingest_tombstones_written = 0;
    stats->layered_table_manager_logops_applied = 0;
    stats->layered_table_manager_logops_skipped = 0;
    stats->layered_table_manager_skip_lsn = 0;
    stats->layered_table_manager_checkpoints_disagg_pick_up_follower = 0;
    stats->layered_table_manager_tables = 0;
    stats->layered_truncate_list_search_calls = 0;
    stats->layered_truncate_list_gc_runs = 0;
    stats->layered_truncate_list_gc_entries_removed = 0;
    stats->layered_truncate_list_search_entries_walked = 0;
    stats->layered_truncate_list_gc_entries_examined = 0;
    stats->layered_truncate_list_entries_inserted = 0;
    stats->layered_truncate_list_clear_entries_removed = 0;
    stats->layered_truncate_list_rollback_entries_removed = 0;
    stats->layered_truncate_list_search_hits = 0;
    stats->layered_truncate_list_search_misses = 0;
    stats->layered_truncate_list_write_conflicts = 0;
    stats->live_restore_bytes_copied = 0;
    /* not clearing live_restore_work_remaining */
    stats->live_restore_source_read_count = 0;
    stats->live_restore_hist_source_read_latency_lt2 = 0;
    stats->live_restore_hist_source_read_latency_lt5 = 0;
    stats->live_restore_hist_source_read_latency_lt10 = 0;
    stats->live_restore_hist_source_read_latency_lt50 = 0;
    stats->live_restore_hist_source_read_latency_lt100 = 0;
    stats->live_restore_hist_source_read_latency_lt250 = 0;
    stats->live_restore_hist_source_read_latency_lt500 = 0;
    stats->live_restore_hist_source_read_latency_lt1000 = 0;
    stats->live_restore_hist_source_read_latency_gt1000 = 0;
    stats->live_restore_hist_source_read_latency_total_msecs = 0;
    /* not clearing live_restore_state */
    stats->read_reject_count = 0;
    stats->write_reject_count = 0;
    /* not clearing read_load */
    /* not clearing write_load */
    stats->lock_btree_page_count = 0;
    stats->lock_btree_page_wait_application = 0;
    stats->lock_btree_page_wait_internal = 0;
    stats->lock_checkpoint_count = 0;
    stats->lock_checkpoint_wait_application = 0;
    stats->lock_checkpoint_wait_internal = 0;
    stats->lock_dhandle_wait_application = 0;
    stats->lock_dhandle_wait_internal = 0;
    stats->lock_dhandle_read_count = 0;
    stats->lock_dhandle_write_count = 0;
    stats->lock_metadata_count = 0;
    stats->lock_metadata_wait_application = 0;
    stats->lock_metadata_wait_internal = 0;
    stats->lock_schema_count = 0;
    stats->lock_schema_wait_application = 0;
    stats->lock_schema_wait_internal = 0;
    stats->lock_table_wait_application = 0;
    stats->lock_table_wait_internal = 0;
    stats->lock_table_read_count = 0;
    stats->lock_table_write_count = 0;
    stats->lock_truncate_list_wait_application = 0;
    stats->lock_truncate_list_wait_internal = 0;
    stats->lock_truncate_list_read_count = 0;
    stats->lock_truncate_list_write_count = 0;
    stats->lock_txn_global_wait_application = 0;
    stats->lock_txn_global_wait_internal = 0;
    stats->lock_txn_global_read_count = 0;
    stats->lock_txn_global_write_count = 0;
    stats->log_slot_switch_busy = 0;
    stats->log_force_remove_sleep = 0;
    stats->log_bytes_payload = 0;
    stats->log_bytes_written = 0;
    stats->log_zero_fills = 0;
    stats->log_flush = 0;
    stats->log_force_write = 0;
    stats->log_force_write_skip = 0;
    stats->log_compress_writes = 0;
    stats->log_compress_write_fails = 0;
    stats->log_compress_small = 0;
    stats->log_release_write_lsn = 0;
    stats->log_scans = 0;
    stats->log_scan_rereads = 0;
    stats->log_write_lsn = 0;
    stats->log_write_lsn_skip = 0;
    stats->log_sync = 0;
    /* not clearing log_sync_duration */
    stats->log_sync_dir = 0;
    /* not clearing log_sync_dir_duration */
    stats->log_writes = 0;
    stats->log_slot_consolidated = 0;
    /* not clearing log_max_filesize */
    /* not clearing log_prealloc_max */
    stats->log_prealloc_missed = 0;
    stats->log_prealloc_files = 0;
    stats->log_prealloc_used = 0;
    stats->log_scan_records = 0;
    stats->log_slot_close_race = 0;
    stats->log_slot_close_unbuf = 0;
    stats->log_slot_closes = 0;
    stats->log_slot_races = 0;
    stats->log_slot_yield_race = 0;
    stats->log_slot_immediate = 0;
    stats->log_slot_yield_close = 0;
    stats->log_slot_yield_sleep = 0;
    stats->log_slot_yield = 0;
    stats->log_slot_active_closed = 0;
    /* not clearing log_slot_yield_duration */
    stats->log_slot_no_free_slots = 0;
    stats->log_slot_unbuffered = 0;
    stats->log_compress_mem = 0;
    /* not clearing log_buffer_size */
    stats->log_compress_len = 0;
    stats->log_slot_coalesced = 0;
    stats->log_close_yields = 0;
    stats->perf_hist_bmread_latency_lt2 = 0;
    stats->perf_hist_bmread_latency_lt5 = 0;
    stats->perf_hist_bmread_latency_lt10 = 0;
    stats->perf_hist_bmread_latency_lt50 = 0;
    stats->perf_hist_bmread_latency_lt100 = 0;
    stats->perf_hist_bmread_latency_lt250 = 0;
    stats->perf_hist_bmread_latency_lt500 = 0;
    stats->perf_hist_bmread_latency_lt1000 = 0;
    stats->perf_hist_bmread_latency_gt1000 = 0;
    stats->perf_hist_bmread_latency_total_msecs = 0;
    stats->perf_hist_bmwrite_latency_lt2 = 0;
    stats->perf_hist_bmwrite_latency_lt5 = 0;
    stats->perf_hist_bmwrite_latency_lt10 = 0;
    stats->perf_hist_bmwrite_latency_lt50 = 0;
    stats->perf_hist_bmwrite_latency_lt100 = 0;
    stats->perf_hist_bmwrite_latency_lt250 = 0;
    stats->perf_hist_bmwrite_latency_lt500 = 0;
    stats->perf_hist_bmwrite_latency_lt1000 = 0;
    stats->perf_hist_bmwrite_latency_gt1000 = 0;
    stats->perf_hist_bmwrite_latency_total_msecs = 0;
    stats->perf_hist_disaggbmread_latency_lt100 = 0;
    stats->perf_hist_disaggbmread_latency_lt250 = 0;
    stats->perf_hist_disaggbmread_latency_lt500 = 0;
    stats->perf_hist_disaggbmread_latency_lt1000 = 0;
    stats->perf_hist_disaggbmread_latency_lt2500 = 0;
    stats->perf_hist_disaggbmread_latency_lt5000 = 0;
    stats->perf_hist_disaggbmread_latency_lt10000 = 0;
    stats->perf_hist_disaggbmread_latency_gt10000 = 0;
    stats->perf_hist_disaggbmread_latency_total_usecs = 0;
    stats->perf_hist_disaggbmwrite_latency_lt100 = 0;
    stats->perf_hist_disaggbmwrite_latency_lt250 = 0;
    stats->perf_hist_disaggbmwrite_latency_lt500 = 0;
    stats->perf_hist_disaggbmwrite_latency_lt1000 = 0;
    stats->perf_hist_disaggbmwrite_latency_lt2500 = 0;
    stats->perf_hist_disaggbmwrite_latency_lt5000 = 0;
    stats->perf_hist_disaggbmwrite_latency_lt10000 = 0;
    stats->perf_hist_disaggbmwrite_latency_gt10000 = 0;
    stats->perf_hist_disaggbmwrite_latency_total_usecs = 0;
    stats->perf_hist_fswrite_latency_lt2 = 0;
    stats->perf_hist_fswrite_latency_lt5 = 0;
    stats->perf_hist_fswrite_latency_lt10 = 0;
    stats->perf_hist_fswrite_latency_lt50 = 0;
    stats->perf_hist_fswrite_latency_lt100 = 0;
    stats->perf_hist_fswrite_latency_lt250 = 0;
    stats->perf_hist_fswrite_latency_lt500 = 0;
    stats->perf_hist_fswrite_latency_lt1000 = 0;
    stats->perf_hist_fswrite_latency_gt1000 = 0;
    stats->perf_hist_fswrite_latency_total_msecs = 0;
    stats->perf_hist_internal_reconstruct_latency_lt100 = 0;
    stats->perf_hist_internal_reconstruct_latency_lt250 = 0;
    stats->perf_hist_internal_reconstruct_latency_lt500 = 0;
    stats->perf_hist_internal_reconstruct_latency_lt1000 = 0;
    stats->perf_hist_internal_reconstruct_latency_lt2500 = 0;
    stats->perf_hist_internal_reconstruct_latency_lt5000 = 0;
    stats->perf_hist_internal_reconstruct_latency_lt10000 = 0;
    stats->perf_hist_internal_reconstruct_latency_gt10000 = 0;
    stats->perf_hist_internal_reconstruct_latency_total_usecs = 0;
    stats->perf_hist_leaf_reconstruct_latency_lt100 = 0;
    stats->perf_hist_leaf_reconstruct_latency_lt250 = 0;
    stats->perf_hist_leaf_reconstruct_latency_lt500 = 0;
    stats->perf_hist_leaf_reconstruct_latency_lt1000 = 0;
    stats->perf_hist_leaf_reconstruct_latency_lt2500 = 0;
    stats->perf_hist_leaf_reconstruct_latency_lt5000 = 0;
    stats->perf_hist_leaf_reconstruct_latency_lt10000 = 0;
    stats->perf_hist_leaf_reconstruct_latency_gt10000 = 0;
    stats->perf_hist_leaf_reconstruct_latency_total_usecs = 0;
    stats->perf_hist_opread_latency_lt100 = 0;
    stats->perf_hist_opread_latency_lt250 = 0;
    stats->perf_hist_opread_latency_lt500 = 0;
    stats->perf_hist_opread_latency_lt1000 = 0;
    stats->perf_hist_opread_latency_lt2500 = 0;
    stats->perf_hist_opread_latency_lt5000 = 0;
    stats->perf_hist_opread_latency_lt10000 = 0;
    stats->perf_hist_opread_latency_gt10000 = 0;
    stats->perf_hist_opread_latency_total_usecs = 0;
    stats->perf_hist_opwrite_latency_lt100 = 0;
    stats->perf_hist_opwrite_latency_lt250 = 0;
    stats->perf_hist_opwrite_latency_lt500 = 0;
    stats->perf_hist_opwrite_latency_lt1000 = 0;
    stats->perf_hist_opwrite_latency_lt2500 = 0;
    stats->perf_hist_opwrite_latency_lt5000 = 0;
    stats->perf_hist_opwrite_latency_lt10000 = 0;
    stats->perf_hist_opwrite_latency_gt10000 = 0;
    stats->perf_hist_opwrite_latency_total_usecs = 0;
    stats->prefetch_skipped_internal_page = 0;
    stats->prefetch_skipped_no_flag_set = 0;
    stats->prefetch_attempts = 0;
    stats->prefetch_skipped_same_ref = 0;
    stats->prefetch_disk_one = 0;
    stats->prefetch_skipped_no_valid_dhandle = 0;
    stats->prefetch_skipped_disk_read_count = 0;
    stats->prefetch_skipped_internal_session = 0;
    stats->prefetch_skipped_special_handle = 0;
    stats->prefetch_skipped_queue_full = 0;
    stats->prefetch_pages_fail = 0;
    stats->prefetch_pages_queued = 0;
    stats->prefetch_pages_read = 0;
    stats->prefetch_attempts_succeeded = 0;
    stats->prefetch_skipped_error_ok = 0;
    stats->prefetch_skipped_internal_split_gen = 0;
    stats->rec_vlcs_emptied_pages = 0;
    stats->rec_time_window_bytes_ts = 0;
    stats->rec_time_window_bytes_txn = 0;
    stats->rec_average_internal_page_delta_chain_length = 0;
    stats->rec_average_leaf_page_delta_chain_length = 0;
    stats->rec_page_mods_le5 = 0;
    stats->rec_page_mods_le10 = 0;
    stats->rec_page_mods_le20 = 0;
    stats->rec_page_mods_le50 = 0;
    stats->rec_page_mods_le100 = 0;
    stats->rec_page_mods_le200 = 0;
    stats->rec_page_mods_le500 = 0;
    stats->rec_page_mods_gt500 = 0;
    stats->rec_hs_wrapup_next_prev_calls = 0;
    stats->rec_deleted_ref_discarded = 0;
    stats->rec_free_page_id_due_to_failed_replacement_reconciliation = 0;
    stats->rec_page_full_image_internal = 0;
    stats->rec_page_full_image_shared_hs_internal = 0;
    stats->rec_page_full_image_leaf = 0;
    stats->rec_page_full_image_shared_hs_leaf = 0;
    stats->rec_ingest_keep_prepare_rollback = 0;
    stats->rec_page_delta_internal_key_deleted = 0;
    stats->rec_page_delta_internal_key_updated = 0;
    stats->rec_page_delta_internal = 0;
    stats->rec_page_delta_shared_hs_internal = 0;
    stats->rec_multiblock_internal = 0;
    stats->rec_page_delta_leaf = 0;
    stats->rec_page_delta_shared_hs_leaf = 0;
    stats->rec_multiblock_leaf = 0;
    stats->rec_overflow_key_leaf = 0;
    stats->rec_max_internal_page_deltas = 0;
    stats->rec_max_leaf_page_deltas = 0;
    /* not clearing rec_maximum_milliseconds */
    /* not clearing rec_maximum_image_build_milliseconds */
    /* not clearing rec_maximum_hs_wrapup_milliseconds */
    stats->rec_ingest_garbage_collection_keys_disk_image = 0;
    stats->rec_ingest_garbage_collection_keys_update_chain = 0;
    stats->rec_overflow_value = 0;
    stats->rec_page_delta_rejected_chain_size = 0;
    stats->rec_page_delta_rejected_invalid_page_id = 0;
    stats->rec_page_delta_rejected_max_consecutive_exceeded = 0;
    stats->rec_page_delta_rejected_multiblock = 0;
    stats->rec_page_delta_rejected_non_single_page = 0;
    stats->rec_page_delta_rejected_size_threshold = 0;
    stats->rec_page_delta_rejected_delete_threshold = 0;
    stats->rec_page_delta_rejected_zero_entries = 0;
    stats->rec_page_delta_rejected_build_failed = 0;
    stats->rec_pages = 0;
    stats->rec_pages_eviction = 0;
    stats->rec_pages_size_1MB_to_10MB = 0;
    stats->rec_pages_size_10MB_to_100MB = 0;
    stats->rec_pages_size_100MB_to_1GB = 0;
    stats->rec_pages_size_1GB_plus = 0;
    stats->rec_pages_with_prepare = 0;
    stats->rec_pages_with_ts = 0;
    stats->rec_pages_with_txn = 0;
    stats->rec_page_delete = 0;
    stats->rec_page_delta_eligible = 0;
    stats->rec_time_aggr_newest_start_durable_ts = 0;
    stats->rec_time_aggr_newest_stop_durable_ts = 0;
    stats->rec_time_aggr_newest_stop_ts = 0;
    stats->rec_time_aggr_newest_stop_txn = 0;
    stats->rec_time_aggr_newest_txn = 0;
    stats->rec_time_aggr_oldest_start_ts = 0;
    stats->rec_time_aggr_prepared = 0;
    stats->rec_time_window_pages_prepared = 0;
    stats->rec_time_window_pages_durable_start_ts = 0;
    stats->rec_time_window_pages_start_ts = 0;
    stats->rec_time_window_pages_start_txn = 0;
    stats->rec_time_window_pages_durable_stop_ts = 0;
    stats->rec_time_window_pages_stop_ts = 0;
    stats->rec_time_window_pages_stop_txn = 0;
    stats->rec_pages_with_internal_deltas = 0;
    stats->rec_pages_with_leaf_deltas = 0;
    stats->rec_time_window_prepared = 0;
    stats->rec_time_window_durable_start_ts = 0;
    stats->rec_time_window_start_ts = 0;
    stats->rec_time_window_start_txn = 0;
    stats->rec_time_window_durable_stop_ts = 0;
    stats->rec_time_window_stop_ts = 0;
    stats->rec_time_window_stop_txn = 0;
    /* not clearing rec_split_stashed_bytes */
    /* not clearing rec_split_stashed_objects */
    stats->rec_skip_write = 0;
    /* not clearing session_hs_verify_btrees_checked */
    /* not clearing session_open */
    stats->session_query_ts = 0;
    /* not clearing session_table_alter_fail */
    /* not clearing session_table_alter_success */
    /* not clearing session_table_alter_trigger_checkpoint */
    /* not clearing session_table_alter_skip */
    /* not clearing session_table_compact_conflicting_checkpoint */
    stats->session_table_compact_dhandle_success = 0;
    /* not clearing session_table_compact_fail */
    /* not clearing session_table_compact_fail_cache_pressure */
    /* not clearing session_table_compact_bytes_rewrite_inmem */
    stats->session_table_compact_passes = 0;
    /* not clearing session_table_compact_eviction */
    /* not clearing session_table_compact_running */
    /* not clearing session_table_compact_skipped */
    /* not clearing session_table_compact_success */
    /* not clearing session_table_compact_timeout */
    /* not clearing session_table_create_fail */
    /* not clearing session_table_create_success */
    /* not clearing session_table_create_import_fail */
    /* not clearing session_table_create_import_repair */
    /* not clearing session_table_create_import_success */
    /* not clearing session_table_drop_deferred_applied */
    /* not clearing session_table_drop_deferred */
    /* not clearing session_table_drop_fail */
    /* not clearing session_table_drop_success */
    /* not clearing session_table_publish_fail */
    /* not clearing session_table_publish_success */
    /* not clearing session_table_salvage_fail */
    /* not clearing session_table_salvage_success */
    /* not clearing session_table_truncate_fail */
    /* not clearing session_table_truncate_success */
    /* not clearing session_table_verify_fail */
    /* not clearing session_table_verify_hs_keys_checked */
    /* not clearing session_table_verify_success */
    /* not clearing thread_fsync_active */
    /* not clearing thread_read_active */
    /* not clearing thread_write_active */
    stats->application_evict_checkpoint_snapshot = 0;
    stats->application_cache_ops = 0;
    stats->application_cache_interruptible_ops = 0;
    stats->application_cache_uninterruptible_ops = 0;
    stats->application_evict_snapshot_refreshed = 0;
    stats->application_cache_time = 0;
    stats->application_cache_interruptible_time = 0;
    stats->application_cache_uninterruptible_time = 0;
    stats->txn_release_blocked = 0;
    stats->dhandle_lock_blocked = 0;
    stats->page_index_slot_ref_blocked = 0;
    stats->prepared_transition_blocked_page = 0;
    stats->page_busy_blocked = 0;
    stats->page_forcible_evict_blocked = 0;
    stats->page_locked_blocked = 0;
    stats->page_read_blocked = 0;
    stats->page_sleep = 0;
    stats->page_del_rollback_blocked = 0;
    stats->child_modify_blocked_page = 0;
    stats->page_split_restart = 0;
    stats->page_read_skip_deleted = 0;
    stats->txn_prepared_updates = 0;
    stats->txn_prepared_updates_committed = 0;
    stats->txn_prepared_updates_key_repeated = 0;
    stats->txn_prepared_updates_rolledback = 0;
    stats->txn_read_race_prepare_commit = 0;
    stats->txn_read_overflow_remove = 0;
    stats->txn_rollback_oldest_pinned = 0;
    stats->txn_rollback_oldest_id = 0;
    stats->txn_prepare = 0;
    stats->txn_prepare_commit = 0;
    stats->txn_prepare_active = 0;
    stats->txn_prepare_rollback = 0;
    stats->txn_query_ts = 0;
    stats->txn_read_race_prepare_update = 0;
    stats->txn_rts_btrees_applied = 0;
    stats->txn_rts = 0;
    stats->txn_rts_sweep_hs_keys_dryrun = 0;
    stats->txn_rts_hs_stop_older_than_newer_start = 0;
    stats->txn_rts_inconsistent_ckpt = 0;
    stats->txn_rts_keys_removed = 0;
    stats->txn_rts_keys_restored = 0;
    stats->txn_rts_keys_removed_dryrun = 0;
    stats->txn_rts_keys_restored_dryrun = 0;
    stats->txn_rts_pages_visited = 0;
    stats->txn_rts_prepared_fast_truncate_dryrun = 0;
    stats->txn_rts_hs_restore_tombstones = 0;
    stats->txn_rts_hs_restore_updates = 0;
    stats->txn_rts_prepared_fast_truncate = 0;
    stats->txn_rts_btrees_skipped = 0;
    stats->txn_rts_delete_rle_skipped = 0;
    stats->txn_rts_stable_rle_skipped = 0;
    stats->txn_rts_sweep_hs_keys = 0;
    stats->txn_rts_hs_restore_tombstones_dryrun = 0;
    stats->txn_rts_tree_walk_skip_pages = 0;
    stats->txn_rts_upd_aborted = 0;
    stats->txn_rts_hs_restore_updates_dryrun = 0;
    stats->txn_rts_hs_removed = 0;
    stats->txn_rts_upd_aborted_dryrun = 0;
    stats->txn_rts_hs_removed_dryrun = 0;
    stats->txn_sessions_walked = 0;
    stats->txn_set_ts = 0;
    stats->txn_set_ts_durable = 0;
    stats->txn_set_ts_durable_upd = 0;
    stats->txn_set_ts_force = 0;
    stats->txn_set_ts_out_of_order = 0;
    stats->txn_set_ts_oldest = 0;
    stats->txn_set_ts_oldest_upd = 0;
    stats->txn_set_ts_stable = 0;
    stats->txn_set_ts_stable_disagg_epoch = 0;
    stats->txn_set_ts_stable_disagg_epoch_upd = 0;
    stats->txn_set_ts_stable_upd = 0;
    /* not clearing txn_stepdown_epoch_set */
    /* not clearing txn_stepdown_ts_set */
    stats->txn_begin = 0;
    stats->txn_hs_ckpt_duration = 0;
    /* not clearing txn_global_checkpoint_timestamp */
    /* not clearing txn_global_durable_timestamp */
    /* not clearing txn_global_last_checkpoint_schema_epoch */
    /* not clearing txn_global_last_running_timestamp */
    /* not clearing txn_global_newest_timestamp */
    /* not clearing txn_global_oldest_timestamp */
    /* not clearing txn_global_pinned_timestamp */
    /* not clearing txn_global_stable_schema_epoch */
    /* not clearing txn_global_stable_timestamp */
    /* not clearing txn_global_version_cursor_timestamp */
    /* not clearing txn_pinned_readers */
    /* not clearing txn_pinned_range */
    /* not clearing txn_pinned_checkpoint_range */
    /* not clearing txn_pinned_timestamp_lag */
    /* not clearing txn_pinned_timestamp_checkpoint_lag */
    /* not clearing txn_pinned_timestamp_reader_lag */
    /* not clearing txn_pinned_timestamp_oldest */
    /* not clearing txn_timestamp_oldest_active_read */
    /* not clearing txn_rollback_to_stable_running */
    stats->txn_walk_sessions = 0;
    stats->txn_commit = 0;
    stats->txn_rollback = 0;
    stats->txn_rollback_too_large_for_cache = 0;
    stats->txn_truncate_dirty_cache_rollback = 0;
    stats->txn_update_conflict = 0;
    stats->txn_rollback_stepdown = 0;
}

void
__wt_stat_connection_clear_single(WT_CONNECTION_STATS *stats, uint32_t otel_flag)
{
    switch (otel_flag) {
    case WT_STAT_OTEL_COUNTERS:
        __stat_connection_clear_counters(stats);
        return;
    case WT_STAT_OTEL_GAUGES:
        __stat_connection_clear_gauges(stats);
        return;
    case WT_STAT_OTEL_HISTOGRAMS:
        __stat_connection_clear_histograms(stats);
        return;
    case WT_STAT_OTEL_NONE:
        __stat_connection_clear_none(stats);
        return;
    default:
        break;
    }

    __stat_connection_clear_counters(stats);
    __stat_connection_clear_gauges(stats);
    __stat_connection_clear_histograms(stats);
    __stat_connection_clear_none(stats);
}

void
__wt_stat_connection_clear_all(WT_CONNECTION_STATS **stats, uint32_t otel_flag)
{
    u_int i;

    for (i = 0; i < WT_STAT_CONN_COUNTER_SLOTS; ++i)
        __wt_stat_connection_clear_single(stats[i], otel_flag);
}

void
__wt_stat_connection_aggregate(WT_CONNECTION_STATS **from, WT_CONNECTION_STATS *to)
{
    int64_t v;

    to->autocommit_readonly_retry += WT_STAT_CONN_READ(from, autocommit_readonly_retry);
    to->autocommit_update_retry += WT_STAT_CONN_READ(from, autocommit_update_retry);
    to->background_compact_fail += WT_STAT_CONN_READ(from, background_compact_fail);
    to->background_compact_fail_cache_pressure +=
      WT_STAT_CONN_READ(from, background_compact_fail_cache_pressure);
    to->background_compact_interrupted += WT_STAT_CONN_READ(from, background_compact_interrupted);
    to->background_compact_ema += WT_STAT_CONN_READ(from, background_compact_ema);
    to->background_compact_bytes_recovered +=
      WT_STAT_CONN_READ(from, background_compact_bytes_recovered);
    to->background_compact_running += WT_STAT_CONN_READ(from, background_compact_running);
    to->background_compact_skipped_exclude +=
      WT_STAT_CONN_READ(from, background_compact_skipped_exclude);
    to->background_compact_skipped_small_file +=
      WT_STAT_CONN_READ(from, background_compact_skipped_small_file);
    to->background_compact_skipped += WT_STAT_CONN_READ(from, background_compact_skipped);
    to->background_compact_skipped_unsuccessful +=
      WT_STAT_CONN_READ(from, background_compact_skipped_unsuccessful);
    to->background_compact_skipped_no_such_file +=
      WT_STAT_CONN_READ(from, background_compact_skipped_no_such_file);
    to->background_compact_skipped_missing_permissions +=
      WT_STAT_CONN_READ(from, background_compact_skipped_missing_permissions);
    to->background_compact_sleep_cache_pressure +=
      WT_STAT_CONN_READ(from, background_compact_sleep_cache_pressure);
    to->background_compact_success += WT_STAT_CONN_READ(from, background_compact_success);
    to->background_compact_timeout += WT_STAT_CONN_READ(from, background_compact_timeout);
    to->background_compact_files_tracked +=
      WT_STAT_CONN_READ(from, background_compact_files_tracked);
    to->backup_cursor_open += WT_STAT_CONN_READ(from, backup_cursor_open);
    to->backup_dup_open += WT_STAT_CONN_READ(from, backup_dup_open);
    to->backup_granularity += WT_STAT_CONN_READ(from, backup_granularity);
    to->backup_bits_clr += WT_STAT_CONN_READ(from, backup_bits_clr);
    to->backup_incremental += WT_STAT_CONN_READ(from, backup_incremental);
    to->backup_start += WT_STAT_CONN_READ(from, backup_start);
    to->backup_blocks += WT_STAT_CONN_READ(from, backup_blocks);
    to->backup_blocks_compressed += WT_STAT_CONN_READ(from, backup_blocks_compressed);
    to->backup_blocks_uncompressed += WT_STAT_CONN_READ(from, backup_blocks_uncompressed);
    to->disagg_block_hs_byte_read += WT_STAT_CONN_READ(from, disagg_block_hs_byte_read);
    to->disagg_block_hs_byte_write += WT_STAT_CONN_READ(from, disagg_block_hs_byte_write);
    to->disagg_block_get += WT_STAT_CONN_READ(from, disagg_block_get);
    to->disagg_block_get_cold += WT_STAT_CONN_READ(from, disagg_block_get_cold);
    to->disagg_block_hs_get += WT_STAT_CONN_READ(from, disagg_block_hs_get);
    to->disagg_block_plh_put_failed += WT_STAT_CONN_READ(from, disagg_block_plh_put_failed);
    to->disagg_block_page_discard += WT_STAT_CONN_READ(from, disagg_block_page_discard);
    to->disagg_block_put += WT_STAT_CONN_READ(from, disagg_block_put);
    to->disagg_block_put_cold += WT_STAT_CONN_READ(from, disagg_block_put_cold);
    to->disagg_block_hs_put += WT_STAT_CONN_READ(from, disagg_block_hs_put);
    to->disagg_block_read_ahead_frontier +=
      WT_STAT_CONN_READ(from, disagg_block_read_ahead_frontier);
    to->block_preload += WT_STAT_CONN_READ(from, block_preload);
    to->block_read += WT_STAT_CONN_READ(from, block_read);
    to->block_write += WT_STAT_CONN_READ(from, block_write);
    to->block_byte_read += WT_STAT_CONN_READ(from, block_byte_read);
    to->block_byte_read_intl += WT_STAT_CONN_READ(from, block_byte_read_intl);
    to->block_byte_read_intl_disk += WT_STAT_CONN_READ(from, block_byte_read_intl_disk);
    to->block_byte_read_leaf += WT_STAT_CONN_READ(from, block_byte_read_leaf);
    to->block_byte_read_leaf_disk += WT_STAT_CONN_READ(from, block_byte_read_leaf_disk);
    to->block_byte_read_mmap += WT_STAT_CONN_READ(from, block_byte_read_mmap);
    to->block_byte_read_syscall += WT_STAT_CONN_READ(from, block_byte_read_syscall);
    to->block_byte_write_saved_delta_intl +=
      WT_STAT_CONN_READ(from, block_byte_write_saved_delta_intl);
    to->block_byte_write_saved_delta_leaf +=
      WT_STAT_CONN_READ(from, block_byte_write_saved_delta_leaf);
    to->block_byte_write += WT_STAT_CONN_READ(from, block_byte_write);
    to->block_byte_write_compact += WT_STAT_CONN_READ(from, block_byte_write_compact);
    to->block_byte_write_checkpoint += WT_STAT_CONN_READ(from, block_byte_write_checkpoint);
    to->block_byte_write_intl_disk += WT_STAT_CONN_READ(from, block_byte_write_intl_disk);
    to->block_byte_write_intl += WT_STAT_CONN_READ(from, block_byte_write_intl);
    to->block_byte_write_leaf_disk += WT_STAT_CONN_READ(from, block_byte_write_leaf_disk);
    to->block_byte_write_leaf += WT_STAT_CONN_READ(from, block_byte_write_leaf);
    to->block_byte_write_mmap += WT_STAT_CONN_READ(from, block_byte_write_mmap);
    to->block_byte_write_syscall += WT_STAT_CONN_READ(from, block_byte_write_syscall);
    to->block_first_srch_searches += WT_STAT_CONN_READ(from, block_first_srch_searches);
    to->block_first_srch_buckets += WT_STAT_CONN_READ(from, block_first_srch_buckets);
    to->block_map_read += WT_STAT_CONN_READ(from, block_map_read);
    to->block_byte_map_read += WT_STAT_CONN_READ(from, block_byte_map_read);
    to->block_byte_write_intl_delta_lt20 +=
      WT_STAT_CONN_READ(from, block_byte_write_intl_delta_lt20);
    to->block_byte_write_intl_delta_lt40 +=
      WT_STAT_CONN_READ(from, block_byte_write_intl_delta_lt40);
    to->block_byte_write_intl_delta_lt60 +=
      WT_STAT_CONN_READ(from, block_byte_write_intl_delta_lt60);
    to->block_byte_write_intl_delta_lt80 +=
      WT_STAT_CONN_READ(from, block_byte_write_intl_delta_lt80);
    to->block_byte_write_intl_delta_lt100 +=
      WT_STAT_CONN_READ(from, block_byte_write_intl_delta_lt100);
    to->block_byte_write_intl_delta_gt100 +=
      WT_STAT_CONN_READ(from, block_byte_write_intl_delta_gt100);
    to->block_byte_write_leaf_delta_lt20 +=
      WT_STAT_CONN_READ(from, block_byte_write_leaf_delta_lt20);
    to->block_byte_write_leaf_delta_lt40 +=
      WT_STAT_CONN_READ(from, block_byte_write_leaf_delta_lt40);
    to->block_byte_write_leaf_delta_lt60 +=
      WT_STAT_CONN_READ(from, block_byte_write_leaf_delta_lt60);
    to->block_byte_write_leaf_delta_lt80 +=
      WT_STAT_CONN_READ(from, block_byte_write_leaf_delta_lt80);
    to->block_byte_write_leaf_delta_lt100 +=
      WT_STAT_CONN_READ(from, block_byte_write_leaf_delta_lt100);
    to->block_byte_write_leaf_delta_gt100 +=
      WT_STAT_CONN_READ(from, block_byte_write_leaf_delta_gt100);
    to->block_remap_file_resize += WT_STAT_CONN_READ(from, block_remap_file_resize);
    to->block_remap_file_write += WT_STAT_CONN_READ(from, block_remap_file_write);
    to->block_first_srch_walk_time += WT_STAT_CONN_READ(from, block_first_srch_walk_time);
    to->eviction_app_bounded_wait_exceeded +=
      WT_STAT_CONN_READ(from, eviction_app_bounded_wait_exceeded);
    to->eviction_interrupted_by_app += WT_STAT_CONN_READ(from, eviction_interrupted_by_app);
    to->eviction_page_locked_interrupted +=
      WT_STAT_CONN_READ(from, eviction_page_locked_interrupted);
    to->eviction_app_time += WT_STAT_CONN_READ(from, eviction_app_time);
    to->cache_eviction_app_threads_fill_ratio_lt_25 +=
      WT_STAT_CONN_READ(from, cache_eviction_app_threads_fill_ratio_lt_25);
    to->cache_eviction_app_threads_fill_ratio_25_50 +=
      WT_STAT_CONN_READ(from, cache_eviction_app_threads_fill_ratio_25_50);
    to->cache_eviction_app_threads_fill_ratio_50_75 +=
      WT_STAT_CONN_READ(from, cache_eviction_app_threads_fill_ratio_50_75);
    to->cache_eviction_app_threads_fill_ratio_gt_75 +=
      WT_STAT_CONN_READ(from, cache_eviction_app_threads_fill_ratio_gt_75);
    to->cache_eviction_app_threads_skip_updates_dirty_page +=
      WT_STAT_CONN_READ(from, cache_eviction_app_threads_skip_updates_dirty_page);
    to->cache_read_app_count += WT_STAT_CONN_READ(from, cache_read_app_count);
    to->cache_read_app_time += WT_STAT_CONN_READ(from, cache_read_app_time);
    to->cache_write_app_count += WT_STAT_CONN_READ(from, cache_write_app_count);
    to->cache_write_app_time += WT_STAT_CONN_READ(from, cache_write_app_time);
    to->cache_bytes_updates += WT_STAT_CONN_READ(from, cache_bytes_updates);
    to->cache_bytes_updates_ingest += WT_STAT_CONN_READ(from, cache_bytes_updates_ingest);
    to->cache_bytes_updates_stable += WT_STAT_CONN_READ(from, cache_bytes_updates_stable);
    to->cache_bytes_image += WT_STAT_CONN_READ(from, cache_bytes_image);
    to->cache_bytes_image_ingest += WT_STAT_CONN_READ(from, cache_bytes_image_ingest);
    to->cache_bytes_image_stable += WT_STAT_CONN_READ(from, cache_bytes_image_stable);
    to->cache_bytes_hs += WT_STAT_CONN_READ(from, cache_bytes_hs);
    to->cache_bytes_inuse += WT_STAT_CONN_READ(from, cache_bytes_inuse);
    to->cache_bytes_dirty_total += WT_STAT_CONN_READ(from, cache_bytes_dirty_total);
    to->cache_bytes_other += WT_STAT_CONN_READ(from, cache_bytes_other);
    to->cache_scrub_image_bytes += WT_STAT_CONN_READ(from, cache_scrub_image_bytes);
    to->cache_bytes_read += WT_STAT_CONN_READ(from, cache_bytes_read);
    to->cache_read_trimmed_bytes += WT_STAT_CONN_READ(from, cache_read_trimmed_bytes);
    to->cache_bytes_write += WT_STAT_CONN_READ(from, cache_bytes_write);
    to->cache_tolerance_level += WT_STAT_CONN_READ(from, cache_tolerance_level);
    to->cache_eviction_blocked_checkpoint +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_checkpoint);
    to->cache_eviction_blocked_checkpoint_hs +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_checkpoint_hs);
    to->cache_write_restore_scrub_skipped_dirty +=
      WT_STAT_CONN_READ(from, cache_write_restore_scrub_skipped_dirty);
    to->cache_bytes_hs_dirty += WT_STAT_CONN_READ(from, cache_bytes_hs_dirty);
    to->cache_eviction_blocked_disagg_dirty_internal_page +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_disagg_dirty_internal_page);
    to->eviction_disagg_publish_cleared += WT_STAT_CONN_READ(from, eviction_disagg_publish_cleared);
    to->eviction_server_evict_attempt += WT_STAT_CONN_READ(from, eviction_server_evict_attempt);
    to->eviction_worker_evict_attempt += WT_STAT_CONN_READ(from, eviction_worker_evict_attempt);
    to->eviction_server_evict_fail += WT_STAT_CONN_READ(from, eviction_server_evict_fail);
    to->eviction_worker_evict_fail += WT_STAT_CONN_READ(from, eviction_worker_evict_fail);
    to->eviction_get_ref_empty += WT_STAT_CONN_READ(from, eviction_get_ref_empty);
    to->eviction_get_ref_empty2 += WT_STAT_CONN_READ(from, eviction_get_ref_empty2);
    to->eviction_aggressive_set += WT_STAT_CONN_READ(from, eviction_aggressive_set);
    to->eviction_empty_score += WT_STAT_CONN_READ(from, eviction_empty_score);
    to->cache_eviction_blocked_no_ts_checkpoint_race_1 +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_no_ts_checkpoint_race_1);
    to->cache_eviction_blocked_no_ts_checkpoint_race_2 +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_no_ts_checkpoint_race_2);
    to->cache_eviction_blocked_no_ts_checkpoint_race_3 +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_no_ts_checkpoint_race_3);
    to->cache_eviction_blocked_no_ts_checkpoint_race_4 +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_no_ts_checkpoint_race_4);
    to->cache_eviction_blocked_remove_hs_race_with_checkpoint +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_remove_hs_race_with_checkpoint);
    to->cache_eviction_blocked_no_progress +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_no_progress);
    to->eviction_walk_passes += WT_STAT_CONN_READ(from, eviction_walk_passes);
    to->eviction_queue_empty += WT_STAT_CONN_READ(from, eviction_queue_empty);
    to->eviction_queue_not_empty += WT_STAT_CONN_READ(from, eviction_queue_not_empty);
    to->eviction_dhandle_complete_walk += WT_STAT_CONN_READ(from, eviction_dhandle_complete_walk);
    to->eviction_server_push_pages_failed_when_flaging +=
      WT_STAT_CONN_READ(from, eviction_server_push_pages_failed_when_flaging);
    to->eviction_server_pages_queued_ahead_of_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_server_pages_queued_ahead_of_checkpoint);
    to->eviction_server_refill_end_lap_complete +=
      WT_STAT_CONN_READ(from, eviction_server_refill_end_lap_complete);
    to->eviction_server_refill_end_interrupted +=
      WT_STAT_CONN_READ(from, eviction_server_refill_end_interrupted);
    to->eviction_server_refill_end_shutdown +=
      WT_STAT_CONN_READ(from, eviction_server_refill_end_shutdown);
    to->eviction_server_refill_end_filled +=
      WT_STAT_CONN_READ(from, eviction_server_refill_end_filled);
    to->eviction_server_skip_intl_page_non_aggressive +=
      WT_STAT_CONN_READ(from, eviction_server_skip_intl_page_non_aggressive);
    to->eviction_server_skip_pages_already_in_urgent_queue +=
      WT_STAT_CONN_READ(from, eviction_server_skip_pages_already_in_urgent_queue);
    to->cache_eviction_blocked_prefetched +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_prefetched);
    to->eviction_root_pages_skipped += WT_STAT_CONN_READ(from, eviction_root_pages_skipped);
    to->eviction_server_skip_trees_read_only +=
      WT_STAT_CONN_READ(from, eviction_server_skip_trees_read_only);
    to->eviction_server_skip_history_store_pages_with_updates_during_checkpoint +=
      WT_STAT_CONN_READ(
        from, eviction_server_skip_history_store_pages_with_updates_during_checkpoint);
    to->eviction_server_skip_dirty_pages_during_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_server_skip_dirty_pages_during_checkpoint);
    to->eviction_server_skip_disagg_trees_checkpointed +=
      WT_STAT_CONN_READ(from, eviction_server_skip_disagg_trees_checkpointed);
    to->eviction_server_skip_ingest_trees +=
      WT_STAT_CONN_READ(from, eviction_server_skip_ingest_trees);
    to->eviction_server_skip_intl_page_with_active_child +=
      WT_STAT_CONN_READ(from, eviction_server_skip_intl_page_with_active_child);
    to->eviction_server_skip_metatdata_with_history +=
      WT_STAT_CONN_READ(from, eviction_server_skip_metatdata_with_history);
    to->eviction_server_skip_stale_disagg_pages +=
      WT_STAT_CONN_READ(from, eviction_server_skip_stale_disagg_pages);
    to->eviction_server_skip_pages_checkpoint_timestamp +=
      WT_STAT_CONN_READ(from, eviction_server_skip_pages_checkpoint_timestamp);
    to->eviction_server_skip_pages_last_running +=
      WT_STAT_CONN_READ(from, eviction_server_skip_pages_last_running);
    to->eviction_server_skip_pages_prune_timestamp +=
      WT_STAT_CONN_READ(from, eviction_server_skip_pages_prune_timestamp);
    to->eviction_server_skip_pages_prune_timestamp_not_move +=
      WT_STAT_CONN_READ(from, eviction_server_skip_pages_prune_timestamp_not_move);
    to->eviction_server_skip_pages_retry +=
      WT_STAT_CONN_READ(from, eviction_server_skip_pages_retry);
    to->eviction_server_skip_unwanted_pages +=
      WT_STAT_CONN_READ(from, eviction_server_skip_unwanted_pages);
    to->eviction_server_skip_pages_restored_unchanged +=
      WT_STAT_CONN_READ(from, eviction_server_skip_pages_restored_unchanged);
    to->eviction_server_skip_trees_walk_complete +=
      WT_STAT_CONN_READ(from, eviction_server_skip_trees_walk_complete);
    to->eviction_server_skip_stable_trees +=
      WT_STAT_CONN_READ(from, eviction_server_skip_stable_trees);
    to->eviction_server_skip_unwanted_tree +=
      WT_STAT_CONN_READ(from, eviction_server_skip_unwanted_tree);
    to->eviction_server_skip_unwanted_tree_early +=
      WT_STAT_CONN_READ(from, eviction_server_skip_unwanted_tree_early);
    to->eviction_server_skip_trees_too_many_active_walks +=
      WT_STAT_CONN_READ(from, eviction_server_skip_trees_too_many_active_walks);
    to->eviction_server_skip_checkpointing_trees +=
      WT_STAT_CONN_READ(from, eviction_server_skip_checkpointing_trees);
    to->eviction_server_skip_trees_stick_in_cache +=
      WT_STAT_CONN_READ(from, eviction_server_skip_trees_stick_in_cache);
    to->eviction_server_skip_trees_eviction_disabled +=
      WT_STAT_CONN_READ(from, eviction_server_skip_trees_eviction_disabled);
    to->eviction_server_skip_trees_not_useful_before +=
      WT_STAT_CONN_READ(from, eviction_server_skip_trees_not_useful_before);
    to->eviction_server_slept += WT_STAT_CONN_READ(from, eviction_server_slept);
    to->eviction_server_pass_time += WT_STAT_CONN_READ(from, eviction_server_pass_time);
    to->eviction_server_refill_time += WT_STAT_CONN_READ(from, eviction_server_refill_time);
    to->eviction_server_slept_time += WT_STAT_CONN_READ(from, eviction_server_slept_time);
    to->eviction_server_oldest_id_time += WT_STAT_CONN_READ(from, eviction_server_oldest_id_time);
    to->eviction_server_refill_handle_lock_time +=
      WT_STAT_CONN_READ(from, eviction_server_refill_handle_lock_time);
    to->eviction_server_refill_tree_walk_time +=
      WT_STAT_CONN_READ(from, eviction_server_refill_tree_walk_time);
    to->eviction_slow += WT_STAT_CONN_READ(from, eviction_slow);
    to->eviction_walk_leaf_notfound += WT_STAT_CONN_READ(from, eviction_walk_leaf_notfound);
    to->eviction_server_walk_one_page_target_unproductive +=
      WT_STAT_CONN_READ(from, eviction_server_walk_one_page_target_unproductive);
    to->eviction_server_walk_dominating_cache +=
      WT_STAT_CONN_READ(from, eviction_server_walk_dominating_cache);
    to->eviction_server_walk_dominating_cache_unproductive +=
      WT_STAT_CONN_READ(from, eviction_server_walk_dominating_cache_unproductive);
    to->eviction_state += WT_STAT_CONN_READ(from, eviction_state);
    to->eviction_threshold_cache_full_target +=
      WT_STAT_CONN_READ(from, eviction_threshold_cache_full_target);
    to->eviction_threshold_cache_full_trigger +=
      WT_STAT_CONN_READ(from, eviction_threshold_cache_full_trigger);
    to->eviction_threshold_dirty_target += WT_STAT_CONN_READ(from, eviction_threshold_dirty_target);
    to->eviction_threshold_dirty_trigger +=
      WT_STAT_CONN_READ(from, eviction_threshold_dirty_trigger);
    to->eviction_threshold_updates_target +=
      WT_STAT_CONN_READ(from, eviction_threshold_updates_target);
    to->eviction_threshold_updates_trigger +=
      WT_STAT_CONN_READ(from, eviction_threshold_updates_trigger);
    to->eviction_walk_sleeps += WT_STAT_CONN_READ(from, eviction_walk_sleeps);
    to->cache_eviction_pages_queued_updates +=
      WT_STAT_CONN_READ(from, cache_eviction_pages_queued_updates);
    to->cache_eviction_pages_queued_clean +=
      WT_STAT_CONN_READ(from, cache_eviction_pages_queued_clean);
    to->cache_eviction_pages_queued_dirty +=
      WT_STAT_CONN_READ(from, cache_eviction_pages_queued_dirty);
    to->cache_eviction_pages_seen_updates +=
      WT_STAT_CONN_READ(from, cache_eviction_pages_seen_updates);
    to->cache_eviction_pages_seen_clean += WT_STAT_CONN_READ(from, cache_eviction_pages_seen_clean);
    to->cache_eviction_pages_seen_dirty += WT_STAT_CONN_READ(from, cache_eviction_pages_seen_dirty);
    if ((v = WT_STAT_CONN_READ(from, npos_evict_walk_max)) > to->npos_evict_walk_max)
        to->npos_evict_walk_max = v;
    to->eviction_restored_pos += WT_STAT_CONN_READ(from, eviction_restored_pos);
    to->eviction_restored_pos_differ += WT_STAT_CONN_READ(from, eviction_restored_pos_differ);
    to->cache_eviction_target_page_lt10 += WT_STAT_CONN_READ(from, cache_eviction_target_page_lt10);
    to->cache_eviction_target_page_lt32 += WT_STAT_CONN_READ(from, cache_eviction_target_page_lt32);
    to->cache_eviction_target_page_ge128 +=
      WT_STAT_CONN_READ(from, cache_eviction_target_page_ge128);
    to->cache_eviction_target_page_lt64 += WT_STAT_CONN_READ(from, cache_eviction_target_page_lt64);
    to->cache_eviction_target_page_lt128 +=
      WT_STAT_CONN_READ(from, cache_eviction_target_page_lt128);
    to->cache_eviction_target_page_reduced +=
      WT_STAT_CONN_READ(from, cache_eviction_target_page_reduced);
    to->eviction_target_strategy_clean += WT_STAT_CONN_READ(from, eviction_target_strategy_clean);
    to->eviction_target_strategy_dirty += WT_STAT_CONN_READ(from, eviction_target_strategy_dirty);
    to->eviction_target_strategy_updates +=
      WT_STAT_CONN_READ(from, eviction_target_strategy_updates);
    to->eviction_walks_abandoned += WT_STAT_CONN_READ(from, eviction_walks_abandoned);
    to->eviction_walks_stopped += WT_STAT_CONN_READ(from, eviction_walks_stopped);
    to->eviction_walks_gave_up_no_targets +=
      WT_STAT_CONN_READ(from, eviction_walks_gave_up_no_targets);
    to->eviction_walks_gave_up_ratio += WT_STAT_CONN_READ(from, eviction_walks_gave_up_ratio);
    to->eviction_walk_random_returns_null_position +=
      WT_STAT_CONN_READ(from, eviction_walk_random_returns_null_position);
    to->eviction_walks_ended += WT_STAT_CONN_READ(from, eviction_walks_ended);
    to->eviction_walk_restart += WT_STAT_CONN_READ(from, eviction_walk_restart);
    to->eviction_walk_from_root += WT_STAT_CONN_READ(from, eviction_walk_from_root);
    to->eviction_walk_saved_pos += WT_STAT_CONN_READ(from, eviction_walk_saved_pos);
    to->eviction_active_workers += WT_STAT_CONN_READ(from, eviction_active_workers);
    to->eviction_stable_state_workers += WT_STAT_CONN_READ(from, eviction_stable_state_workers);
    to->eviction_ckpt_snapshot_declined += WT_STAT_CONN_READ(from, eviction_ckpt_snapshot_declined);
    to->eviction_walks_active += WT_STAT_CONN_READ(from, eviction_walks_active);
    to->eviction_walks_started += WT_STAT_CONN_READ(from, eviction_walks_started);
    to->eviction_force_no_retry += WT_STAT_CONN_READ(from, eviction_force_no_retry);
    to->eviction_force_hs_fail += WT_STAT_CONN_READ(from, eviction_force_hs_fail);
    to->eviction_force_hs += WT_STAT_CONN_READ(from, eviction_force_hs);
    to->eviction_force_hs_success += WT_STAT_CONN_READ(from, eviction_force_hs_success);
    to->eviction_force_ingest_success += WT_STAT_CONN_READ(from, eviction_force_ingest_success);
    to->eviction_force_clean += WT_STAT_CONN_READ(from, eviction_force_clean);
    to->eviction_force_dirty += WT_STAT_CONN_READ(from, eviction_force_dirty);
    to->eviction_force_long_update_list += WT_STAT_CONN_READ(from, eviction_force_long_update_list);
    to->eviction_force_delete += WT_STAT_CONN_READ(from, eviction_force_delete);
    to->eviction_force_ingest_fail += WT_STAT_CONN_READ(from, eviction_force_ingest_fail);
    to->eviction_force += WT_STAT_CONN_READ(from, eviction_force);
    to->eviction_force_fail += WT_STAT_CONN_READ(from, eviction_force_fail);
    to->cache_eviction_blocked_prune_timestamp +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_prune_timestamp);
    to->cache_eviction_blocked_hazard += WT_STAT_CONN_READ(from, cache_eviction_blocked_hazard);
    to->cache_hazard_checks += WT_STAT_CONN_READ(from, cache_hazard_checks);
    to->cache_hazard_walks += WT_STAT_CONN_READ(from, cache_hazard_walks);
    if ((v = WT_STAT_CONN_READ(from, cache_hazard_max)) > to->cache_hazard_max)
        to->cache_hazard_max = v;
    to->cache_eviction_hs_cursor_not_cached +=
      WT_STAT_CONN_READ(from, cache_eviction_hs_cursor_not_cached);
    to->cache_hs_insert += WT_STAT_CONN_READ(from, cache_hs_insert);
    to->cache_hs_insert_restart += WT_STAT_CONN_READ(from, cache_hs_insert_restart);
    to->cache_hs_key_processed += WT_STAT_CONN_READ(from, cache_hs_key_processed);
    to->cache_hs_ondisk_max += WT_STAT_CONN_READ(from, cache_hs_ondisk_max);
    to->cache_hs_ondisk += WT_STAT_CONN_READ(from, cache_hs_ondisk);
    to->cache_hs_read += WT_STAT_CONN_READ(from, cache_hs_read);
    to->cache_hs_read_miss += WT_STAT_CONN_READ(from, cache_hs_read_miss);
    to->cache_hs_read_squash += WT_STAT_CONN_READ(from, cache_hs_read_squash);
    to->cache_hs_order_lose_durable_timestamp +=
      WT_STAT_CONN_READ(from, cache_hs_order_lose_durable_timestamp);
    to->cache_hs_key_truncate_rts_unstable +=
      WT_STAT_CONN_READ(from, cache_hs_key_truncate_rts_unstable);
    to->cache_hs_key_truncate_rts += WT_STAT_CONN_READ(from, cache_hs_key_truncate_rts);
    to->cache_hs_btree_truncate += WT_STAT_CONN_READ(from, cache_hs_btree_truncate);
    to->cache_hs_key_truncate += WT_STAT_CONN_READ(from, cache_hs_key_truncate);
    to->cache_hs_order_remove += WT_STAT_CONN_READ(from, cache_hs_order_remove);
    to->cache_hs_key_truncate_onpage_removal +=
      WT_STAT_CONN_READ(from, cache_hs_key_truncate_onpage_removal);
    to->cache_hs_btree_truncate_dryrun += WT_STAT_CONN_READ(from, cache_hs_btree_truncate_dryrun);
    to->cache_hs_key_truncate_rts_unstable_dryrun +=
      WT_STAT_CONN_READ(from, cache_hs_key_truncate_rts_unstable_dryrun);
    to->cache_hs_key_truncate_rts_dryrun +=
      WT_STAT_CONN_READ(from, cache_hs_key_truncate_rts_dryrun);
    to->cache_hs_update_processed += WT_STAT_CONN_READ(from, cache_hs_update_processed);
    to->cache_hs_order_reinsert += WT_STAT_CONN_READ(from, cache_hs_order_reinsert);
    to->cache_hs_write_squash += WT_STAT_CONN_READ(from, cache_hs_write_squash);
    to->cache_inmem_splittable += WT_STAT_CONN_READ(from, cache_inmem_splittable);
    to->cache_inmem_split += WT_STAT_CONN_READ(from, cache_inmem_split);
    to->cache_inmem_split_ingest += WT_STAT_CONN_READ(from, cache_inmem_split_ingest);
    to->eviction_ingest_success += WT_STAT_CONN_READ(from, eviction_ingest_success);
    to->cache_eviction_blocked_internal_page_split +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_internal_page_split);
    to->cache_eviction_internal += WT_STAT_CONN_READ(from, cache_eviction_internal);
    to->eviction_internal_pages_queued += WT_STAT_CONN_READ(from, eviction_internal_pages_queued);
    to->cache_read_internal += WT_STAT_CONN_READ(from, cache_read_internal);
    to->eviction_internal_pages_seen += WT_STAT_CONN_READ(from, eviction_internal_pages_seen);
    to->eviction_internal_pages_already_queued +=
      WT_STAT_CONN_READ(from, eviction_internal_pages_already_queued);
    to->cache_eviction_split_internal += WT_STAT_CONN_READ(from, cache_eviction_split_internal);
    to->cache_pages_inuse_leaf += WT_STAT_CONN_READ(from, cache_pages_inuse_leaf);
    to->cache_read_leaf += WT_STAT_CONN_READ(from, cache_read_leaf);
    to->cache_eviction_split_leaf += WT_STAT_CONN_READ(from, cache_eviction_split_leaf);
    to->cache_eviction_random_sample_inmem_root +=
      WT_STAT_CONN_READ(from, cache_eviction_random_sample_inmem_root);
    to->cache_bytes_max += WT_STAT_CONN_READ(from, cache_bytes_max);
    to->eviction_maximum_clean_page_size_per_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_maximum_clean_page_size_per_checkpoint);
    to->eviction_maximum_dirty_page_size_per_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_maximum_dirty_page_size_per_checkpoint);
    to->eviction_maximum_unvisited_gen_gap +=
      WT_STAT_CONN_READ(from, eviction_maximum_unvisited_gen_gap);
    to->eviction_maximum_unvisited_gen_gap_per_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_maximum_unvisited_gen_gap_per_checkpoint);
    to->eviction_maximum_visited_gen_gap +=
      WT_STAT_CONN_READ(from, eviction_maximum_visited_gen_gap);
    to->eviction_maximum_visited_gen_gap_per_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_maximum_visited_gen_gap_per_checkpoint);
    to->eviction_maximum_milliseconds += WT_STAT_CONN_READ(from, eviction_maximum_milliseconds);
    to->eviction_maximum_milliseconds_per_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_maximum_milliseconds_per_checkpoint);
    to->eviction_maximum_attempts_to_queue_page +=
      WT_STAT_CONN_READ(from, eviction_maximum_attempts_to_queue_page);
    to->eviction_maximum_attempts_to_evict_page +=
      WT_STAT_CONN_READ(from, eviction_maximum_attempts_to_evict_page);
    to->eviction_maximum_updates_page_size_per_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_maximum_updates_page_size_per_checkpoint);
    to->eviction_app_dirty_attempt += WT_STAT_CONN_READ(from, eviction_app_dirty_attempt);
    to->eviction_app_dirty_fail += WT_STAT_CONN_READ(from, eviction_app_dirty_fail);
    to->cache_eviction_dirty += WT_STAT_CONN_READ(from, cache_eviction_dirty);
    to->cache_eviction_blocked_multi_block_reconciliation_during_checkpoint +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_multi_block_reconciliation_during_checkpoint);
    if ((v = WT_STAT_CONN_READ(from, npos_read_walk_max)) > to->npos_read_walk_max)
        to->npos_read_walk_max = v;
    to->cache_read_internal_delta += WT_STAT_CONN_READ(from, cache_read_internal_delta);
    to->cache_read_leaf_delta += WT_STAT_CONN_READ(from, cache_read_leaf_delta);
    to->cache_eviction_trigger_dirty_reached +=
      WT_STAT_CONN_READ(from, cache_eviction_trigger_dirty_reached);
    to->cache_eviction_trigger_reached += WT_STAT_CONN_READ(from, cache_eviction_trigger_reached);
    to->cache_eviction_trigger_updates_reached +=
      WT_STAT_CONN_READ(from, cache_eviction_trigger_updates_reached);
    to->cache_cas_btree_max_lsn_race += WT_STAT_CONN_READ(from, cache_cas_btree_max_lsn_race);
    to->cache_obsolete_updates_removed += WT_STAT_CONN_READ(from, cache_obsolete_updates_removed);
    to->eviction_timed_out_ops += WT_STAT_CONN_READ(from, eviction_timed_out_ops);
    to->cache_eviction_blocked_overflow_keys +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_overflow_keys);
    to->cache_read_overflow += WT_STAT_CONN_READ(from, cache_read_overflow);
    to->eviction_app_attempt += WT_STAT_CONN_READ(from, eviction_app_attempt);
    to->eviction_app_fail += WT_STAT_CONN_READ(from, eviction_app_fail);
    to->cache_eviction_blocked_materialization +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_materialization);
    to->cache_eviction_blocked_disagg_next_checkpoint +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_disagg_next_checkpoint);
    to->cache_eviction_deepen += WT_STAT_CONN_READ(from, cache_eviction_deepen);
    to->cache_write_hs += WT_STAT_CONN_READ(from, cache_write_hs);
    to->eviction_pages_remaining_in_queue +=
      WT_STAT_CONN_READ(from, eviction_pages_remaining_in_queue);
    to->eviction_consider_prefetch += WT_STAT_CONN_READ(from, eviction_consider_prefetch);
    to->cache_pages_inuse += WT_STAT_CONN_READ(from, cache_pages_inuse);
    to->cache_pages_inuse_ingest += WT_STAT_CONN_READ(from, cache_pages_inuse_ingest);
    to->cache_pages_inuse_stable += WT_STAT_CONN_READ(from, cache_pages_inuse_stable);
    to->cache_truncate_txn_uncommitted_bytes +=
      WT_STAT_CONN_READ(from, cache_truncate_txn_uncommitted_bytes);
    to->cache_eviction_dirty_obsolete_tw +=
      WT_STAT_CONN_READ(from, cache_eviction_dirty_obsolete_tw);
    to->cache_eviction_ahead_of_last_materialized_lsn +=
      WT_STAT_CONN_READ(from, cache_eviction_ahead_of_last_materialized_lsn);
    to->eviction_pages_in_parallel_with_checkpoint +=
      WT_STAT_CONN_READ(from, eviction_pages_in_parallel_with_checkpoint);
    to->eviction_pages_ordinary_queued += WT_STAT_CONN_READ(from, eviction_pages_ordinary_queued);
    to->eviction_pages_queued_post_lru += WT_STAT_CONN_READ(from, eviction_pages_queued_post_lru);
    to->eviction_pages_queued_urgent += WT_STAT_CONN_READ(from, eviction_pages_queued_urgent);
    to->eviction_pages_queued_oldest += WT_STAT_CONN_READ(from, eviction_pages_queued_oldest);
    to->eviction_pages_queued_urgent_hs_dirty +=
      WT_STAT_CONN_READ(from, eviction_pages_queued_urgent_hs_dirty);
    to->cache_read += WT_STAT_CONN_READ(from, cache_read);
    to->cache_read_deleted += WT_STAT_CONN_READ(from, cache_read_deleted);
    to->cache_read_deleted_prepared += WT_STAT_CONN_READ(from, cache_read_deleted_prepared);
    to->cache_read_checkpoint += WT_STAT_CONN_READ(from, cache_read_checkpoint);
    to->cache_read_trimmed += WT_STAT_CONN_READ(from, cache_read_trimmed);
    to->eviction_clear_ordinary += WT_STAT_CONN_READ(from, eviction_clear_ordinary);
    to->cache_pages_requested += WT_STAT_CONN_READ(from, cache_pages_requested);
    to->cache_pages_prefetch += WT_STAT_CONN_READ(from, cache_pages_prefetch);
    to->cache_pages_requested_internal += WT_STAT_CONN_READ(from, cache_pages_requested_internal);
    to->cache_pages_requested_leaf += WT_STAT_CONN_READ(from, cache_pages_requested_leaf);
    to->cache_pages_requested_hs += WT_STAT_CONN_READ(from, cache_pages_requested_hs);
    to->cache_eviction_pages_seen += WT_STAT_CONN_READ(from, cache_eviction_pages_seen);
    to->eviction_pages_already_queued += WT_STAT_CONN_READ(from, eviction_pages_already_queued);
    to->eviction_fail += WT_STAT_CONN_READ(from, eviction_fail);
    to->eviction_fail_active_children_on_an_internal_page +=
      WT_STAT_CONN_READ(from, eviction_fail_active_children_on_an_internal_page);
    to->eviction_fail_in_reconciliation += WT_STAT_CONN_READ(from, eviction_fail_in_reconciliation);
    to->eviction_fail_checkpoint_no_ts += WT_STAT_CONN_READ(from, eviction_fail_checkpoint_no_ts);
    to->eviction_fail_ingest += WT_STAT_CONN_READ(from, eviction_fail_ingest);
    to->eviction_walk += WT_STAT_CONN_READ(from, eviction_walk);
    to->cache_scrub_image_pages += WT_STAT_CONN_READ(from, cache_scrub_image_pages);
    to->cache_eviction_multiblock_checkpoint_flagged +=
      WT_STAT_CONN_READ(from, cache_eviction_multiblock_checkpoint_flagged);
    to->cache_eviction_multiblock_split_re_reconciled +=
      WT_STAT_CONN_READ(from, cache_eviction_multiblock_split_re_reconciled);
    to->cache_write += WT_STAT_CONN_READ(from, cache_write);
    to->cache_write_restore_scrub_checkpoint +=
      WT_STAT_CONN_READ(from, cache_write_restore_scrub_checkpoint);
    to->cache_write_restore_invisible += WT_STAT_CONN_READ(from, cache_write_restore_invisible);
    to->cache_write_restore_scrub += WT_STAT_CONN_READ(from, cache_write_restore_scrub);
    to->cache_top_dirty_pct += WT_STAT_CONN_READ(from, cache_top_dirty_pct);
    to->cache_top5_dirty_pct += WT_STAT_CONN_READ(from, cache_top5_dirty_pct);
    to->cache_top_updates_pct += WT_STAT_CONN_READ(from, cache_top_updates_pct);
    to->cache_top5_updates_pct += WT_STAT_CONN_READ(from, cache_top5_updates_pct);
    to->cache_top_inuse_pct += WT_STAT_CONN_READ(from, cache_top_inuse_pct);
    to->cache_top5_inuse_pct += WT_STAT_CONN_READ(from, cache_top5_inuse_pct);
    to->cache_overhead += WT_STAT_CONN_READ(from, cache_overhead);
    to->cache_eviction_blocked_precise_checkpoint +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_precise_checkpoint);
    to->cache_evict_split_failed_lock += WT_STAT_CONN_READ(from, cache_evict_split_failed_lock);
    to->cache_eviction_blocked_recently_modified +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_recently_modified);
    to->cache_scrub_restore += WT_STAT_CONN_READ(from, cache_scrub_restore);
    to->cache_reverse_splits += WT_STAT_CONN_READ(from, cache_reverse_splits);
    to->cache_reverse_splits_skipped_vlcs +=
      WT_STAT_CONN_READ(from, cache_reverse_splits_skipped_vlcs);
    to->cache_shared_dsk_lock_contention +=
      WT_STAT_CONN_READ(from, cache_shared_dsk_lock_contention);
    to->cache_shared_dsk_bytes_duplicate +=
      WT_STAT_CONN_READ(from, cache_shared_dsk_bytes_duplicate);
    to->cache_shared_dsk_hash_size += WT_STAT_CONN_READ(from, cache_shared_dsk_hash_size);
    to->cache_shared_dsk_hit += WT_STAT_CONN_READ(from, cache_shared_dsk_hit);
    to->cache_shared_dsk_miss += WT_STAT_CONN_READ(from, cache_shared_dsk_miss);
    to->cache_eviction_hs_shared_cursor_not_cached +=
      WT_STAT_CONN_READ(from, cache_eviction_hs_shared_cursor_not_cached);
    to->cache_read_delta_updates += WT_STAT_CONN_READ(from, cache_read_delta_updates);
    to->cache_read_restored_tombstone_bytes +=
      WT_STAT_CONN_READ(from, cache_read_restored_tombstone_bytes);
    to->cache_hs_insert_full_update += WT_STAT_CONN_READ(from, cache_hs_insert_full_update);
    to->cache_hs_insert_reverse_modify += WT_STAT_CONN_READ(from, cache_hs_insert_reverse_modify);
    to->eviction_refill_waiters += WT_STAT_CONN_READ(from, eviction_refill_waiters);
    to->eviction_worker_lock_wait_time += WT_STAT_CONN_READ(from, eviction_worker_lock_wait_time);
    to->eviction_reentry_hs_eviction_milliseconds +=
      WT_STAT_CONN_READ(from, eviction_reentry_hs_eviction_milliseconds);
    to->cache_bytes_internal += WT_STAT_CONN_READ(from, cache_bytes_internal);
    to->cache_bytes_internal_ingest += WT_STAT_CONN_READ(from, cache_bytes_internal_ingest);
    to->cache_bytes_internal_stable += WT_STAT_CONN_READ(from, cache_bytes_internal_stable);
    to->cache_bytes_leaf += WT_STAT_CONN_READ(from, cache_bytes_leaf);
    to->cache_bytes_leaf_ingest += WT_STAT_CONN_READ(from, cache_bytes_leaf_ingest);
    to->cache_bytes_leaf_stable += WT_STAT_CONN_READ(from, cache_bytes_leaf_stable);
    to->cache_bytes_dirty += WT_STAT_CONN_READ(from, cache_bytes_dirty);
    to->cache_bytes_dirty_ingest += WT_STAT_CONN_READ(from, cache_bytes_dirty_ingest);
    to->cache_bytes_dirty_stable += WT_STAT_CONN_READ(from, cache_bytes_dirty_stable);
    to->cache_bytes_dirty_internal += WT_STAT_CONN_READ(from, cache_bytes_dirty_internal);
    to->cache_bytes_dirty_internal_ingest +=
      WT_STAT_CONN_READ(from, cache_bytes_dirty_internal_ingest);
    to->cache_bytes_dirty_internal_stable +=
      WT_STAT_CONN_READ(from, cache_bytes_dirty_internal_stable);
    to->cache_bytes_dirty_leaf += WT_STAT_CONN_READ(from, cache_bytes_dirty_leaf);
    to->cache_bytes_dirty_leaf_ingest += WT_STAT_CONN_READ(from, cache_bytes_dirty_leaf_ingest);
    to->cache_bytes_dirty_leaf_stable += WT_STAT_CONN_READ(from, cache_bytes_dirty_leaf_stable);
    to->cache_pages_dirty += WT_STAT_CONN_READ(from, cache_pages_dirty);
    to->cache_pages_dirty_ingest += WT_STAT_CONN_READ(from, cache_pages_dirty_ingest);
    to->cache_pages_dirty_stable += WT_STAT_CONN_READ(from, cache_pages_dirty_stable);
    to->cache_trees_16mb_256mb += WT_STAT_CONN_READ(from, cache_trees_16mb_256mb);
    to->cache_trees_1mb_16mb += WT_STAT_CONN_READ(from, cache_trees_1mb_16mb);
    to->cache_trees_ge_256mb += WT_STAT_CONN_READ(from, cache_trees_ge_256mb);
    to->cache_trees_dirty_leaf += WT_STAT_CONN_READ(from, cache_trees_dirty_leaf);
    to->cache_trees_lt_1mb += WT_STAT_CONN_READ(from, cache_trees_lt_1mb);
    to->cache_trees_no_leaf += WT_STAT_CONN_READ(from, cache_trees_no_leaf);
    to->cache_eviction_blocked_uncommitted_truncate +=
      WT_STAT_CONN_READ(from, cache_eviction_blocked_uncommitted_truncate);
    to->cache_eviction_clean += WT_STAT_CONN_READ(from, cache_eviction_clean);
    to->cache_bytes_hs_updates += WT_STAT_CONN_READ(from, cache_bytes_hs_updates);
    to->cache_updates_txn_uncommitted_bytes +=
      WT_STAT_CONN_READ(from, cache_updates_txn_uncommitted_bytes);
    to->cache_updates_txn_uncommitted_count +=
      WT_STAT_CONN_READ(from, cache_updates_txn_uncommitted_count);
    to->fsync_all_fh_total += WT_STAT_CONN_READ(from, fsync_all_fh_total);
    to->fsync_all_fh += WT_STAT_CONN_READ(from, fsync_all_fh);
    to->fsync_all_time += WT_STAT_CONN_READ(from, fsync_all_time);
    to->capacity_bytes_read += WT_STAT_CONN_READ(from, capacity_bytes_read);
    to->capacity_bytes_ckpt += WT_STAT_CONN_READ(from, capacity_bytes_ckpt);
    to->capacity_bytes_evict += WT_STAT_CONN_READ(from, capacity_bytes_evict);
    to->capacity_bytes_log += WT_STAT_CONN_READ(from, capacity_bytes_log);
    to->capacity_bytes_written += WT_STAT_CONN_READ(from, capacity_bytes_written);
    to->capacity_threshold += WT_STAT_CONN_READ(from, capacity_threshold);
    to->capacity_time_total += WT_STAT_CONN_READ(from, capacity_time_total);
    to->capacity_time_ckpt += WT_STAT_CONN_READ(from, capacity_time_ckpt);
    to->capacity_time_evict += WT_STAT_CONN_READ(from, capacity_time_evict);
    to->capacity_time_log += WT_STAT_CONN_READ(from, capacity_time_log);
    to->capacity_time_read += WT_STAT_CONN_READ(from, capacity_time_read);
    to->checkpoint_cleanup_thread_start += WT_STAT_CONN_READ(from, checkpoint_cleanup_thread_start);
    to->checkpoint_cleanup_thread_stop += WT_STAT_CONN_READ(from, checkpoint_cleanup_thread_stop);
    to->checkpoint_cleanup_pages_deleted_not_visible_all +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_pages_deleted_not_visible_all);
    to->checkpoint_cleanup_duration += WT_STAT_CONN_READ(from, checkpoint_cleanup_duration);
    to->checkpoint_cleanup_handle_processed +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_handle_processed);
    to->checkpoint_cleanup_inmem_pages_visited +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_inmem_pages_visited);
    to->checkpoint_cleanup_pages_evict += WT_STAT_CONN_READ(from, checkpoint_cleanup_pages_evict);
    to->checkpoint_cleanup_pages_obsolete_tw +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_pages_obsolete_tw);
    to->checkpoint_cleanup_pages_read_reclaim_space +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_pages_read_reclaim_space);
    to->checkpoint_cleanup_pages_read_obsolete_tw +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_pages_read_obsolete_tw);
    to->checkpoint_cleanup_pages_removed +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_pages_removed);
    to->checkpoint_cleanup_pages_walk_skipped +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_pages_walk_skipped);
    to->checkpoint_cleanup_pages_visited +=
      WT_STAT_CONN_READ(from, checkpoint_cleanup_pages_visited);
    to->checkpoint_cleanup_success += WT_STAT_CONN_READ(from, checkpoint_cleanup_success);
    to->checkpoint_snapshot_acquired += WT_STAT_CONN_READ(from, checkpoint_snapshot_acquired);
    to->checkpoint_skipped += WT_STAT_CONN_READ(from, checkpoint_skipped);
    to->checkpoint_fsync_post += WT_STAT_CONN_READ(from, checkpoint_fsync_post);
    to->checkpoint_fsync_post_duration += WT_STAT_CONN_READ(from, checkpoint_fsync_post_duration);
    to->checkpoint_generation += WT_STAT_CONN_READ(from, checkpoint_generation);
    to->checkpoint_time_max += WT_STAT_CONN_READ(from, checkpoint_time_max);
    to->checkpoint_disagg_metadata_apply +=
      WT_STAT_CONN_READ(from, checkpoint_disagg_metadata_apply);
    to->checkpoint_disagg_metadata_unstable +=
      WT_STAT_CONN_READ(from, checkpoint_disagg_metadata_unstable);
    to->checkpoint_time_min += WT_STAT_CONN_READ(from, checkpoint_time_min);
    to->checkpoint_handle_drop_duration += WT_STAT_CONN_READ(from, checkpoint_handle_drop_duration);
    to->checkpoint_handle_duration += WT_STAT_CONN_READ(from, checkpoint_handle_duration);
    to->checkpoint_handle_apply_duration +=
      WT_STAT_CONN_READ(from, checkpoint_handle_apply_duration);
    to->checkpoint_handle_skip_duration += WT_STAT_CONN_READ(from, checkpoint_handle_skip_duration);
    to->checkpoint_handle_lock_duration += WT_STAT_CONN_READ(from, checkpoint_handle_lock_duration);
    to->checkpoint_handle_applied += WT_STAT_CONN_READ(from, checkpoint_handle_applied);
    to->checkpoint_handle_dropped += WT_STAT_CONN_READ(from, checkpoint_handle_dropped);
    to->checkpoint_handle_locked += WT_STAT_CONN_READ(from, checkpoint_handle_locked);
    to->checkpoint_handle_skipped += WT_STAT_CONN_READ(from, checkpoint_handle_skipped);
    to->checkpoint_handle_walked += WT_STAT_CONN_READ(from, checkpoint_handle_walked);
    to->checkpoint_time_recent += WT_STAT_CONN_READ(from, checkpoint_time_recent);
    to->checkpoint_pages_reconciled_bytes +=
      WT_STAT_CONN_READ(from, checkpoint_pages_reconciled_bytes);
    to->checkpoints_api += WT_STAT_CONN_READ(from, checkpoints_api);
    to->checkpoints_compact += WT_STAT_CONN_READ(from, checkpoints_compact);
    to->checkpoint_sync += WT_STAT_CONN_READ(from, checkpoint_sync);
    to->checkpoint_presync += WT_STAT_CONN_READ(from, checkpoint_presync);
    to->checkpoint_hs_pages_reconciled += WT_STAT_CONN_READ(from, checkpoint_hs_pages_reconciled);
    to->checkpoint_hs_pages_skipped_new_dirty +=
      WT_STAT_CONN_READ(from, checkpoint_hs_pages_skipped_new_dirty);
    to->checkpoint_pages_visited_internal +=
      WT_STAT_CONN_READ(from, checkpoint_pages_visited_internal);
    to->checkpoint_pages_visited_leaf += WT_STAT_CONN_READ(from, checkpoint_pages_visited_leaf);
    to->checkpoint_pages_reconciled += WT_STAT_CONN_READ(from, checkpoint_pages_reconciled);
    to->checkpoint_parallel_pages_reconciled +=
      WT_STAT_CONN_READ(from, checkpoint_parallel_pages_reconciled);
    to->checkpoint_pages_reconciliation_skipped_evict_snapshot +=
      WT_STAT_CONN_READ(from, checkpoint_pages_reconciliation_skipped_evict_snapshot);
    to->checkpoint_prep_running += WT_STAT_CONN_READ(from, checkpoint_prep_running);
    to->checkpoint_prep_max += WT_STAT_CONN_READ(from, checkpoint_prep_max);
    to->checkpoint_prep_min += WT_STAT_CONN_READ(from, checkpoint_prep_min);
    to->checkpoint_prep_recent += WT_STAT_CONN_READ(from, checkpoint_prep_recent);
    to->checkpoint_prep_total += WT_STAT_CONN_READ(from, checkpoint_prep_total);
    to->checkpoint_state += WT_STAT_CONN_READ(from, checkpoint_state);
    to->checkpoint_scrub_target += WT_STAT_CONN_READ(from, checkpoint_scrub_target);
    to->checkpoint_scrub_max += WT_STAT_CONN_READ(from, checkpoint_scrub_max);
    to->checkpoint_scrub_min += WT_STAT_CONN_READ(from, checkpoint_scrub_min);
    to->checkpoint_scrub_recent += WT_STAT_CONN_READ(from, checkpoint_scrub_recent);
    to->checkpoint_scrub_total += WT_STAT_CONN_READ(from, checkpoint_scrub_total);
    to->checkpoint_disagg_metadata_drain_time +=
      WT_STAT_CONN_READ(from, checkpoint_disagg_metadata_drain_time);
    to->checkpoint_stepdown_time_max += WT_STAT_CONN_READ(from, checkpoint_stepdown_time_max);
    to->checkpoint_stepdown_time_min += WT_STAT_CONN_READ(from, checkpoint_stepdown_time_min);
    to->checkpoint_stepdown_time_recent += WT_STAT_CONN_READ(from, checkpoint_stepdown_time_recent);
    to->checkpoint_stepdown_time_total += WT_STAT_CONN_READ(from, checkpoint_stepdown_time_total);
    to->checkpoint_stop_stress_active += WT_STAT_CONN_READ(from, checkpoint_stop_stress_active);
    to->checkpoint_sync_rec_pct += WT_STAT_CONN_READ(from, checkpoint_sync_rec_pct);
    to->checkpoint_tree_duration += WT_STAT_CONN_READ(from, checkpoint_tree_duration);
    to->checkpoint_parallel_wait_time += WT_STAT_CONN_READ(from, checkpoint_parallel_wait_time);
    to->checkpoint_walk_time += WT_STAT_CONN_READ(from, checkpoint_walk_time);
    to->checkpoints_total_failed += WT_STAT_CONN_READ(from, checkpoints_total_failed);
    to->checkpoints_total_succeed += WT_STAT_CONN_READ(from, checkpoints_total_succeed);
    to->checkpoint_time_total += WT_STAT_CONN_READ(from, checkpoint_time_total);
    to->checkpoint_rec_stable_write += WT_STAT_CONN_READ(from, checkpoint_rec_stable_write);
    to->checkpoint_wait_reduce_dirty += WT_STAT_CONN_READ(from, checkpoint_wait_reduce_dirty);
    to->cond_auto_wait_reset += WT_STAT_CONN_READ(from, cond_auto_wait_reset);
    to->cond_auto_wait += WT_STAT_CONN_READ(from, cond_auto_wait);
    to->cond_auto_wait_skipped += WT_STAT_CONN_READ(from, cond_auto_wait_skipped);
    to->btree_open += WT_STAT_CONN_READ(from, btree_open);
    to->cond_signal_n_signals += WT_STAT_CONN_READ(from, cond_signal_n_signals);
    to->cond_signal_n_broadcast += WT_STAT_CONN_READ(from, cond_signal_n_broadcast);
    to->time_travel += WT_STAT_CONN_READ(from, time_travel);
    to->file_open += WT_STAT_CONN_READ(from, file_open);
    to->buckets_dh += WT_STAT_CONN_READ(from, buckets_dh);
    to->buckets += WT_STAT_CONN_READ(from, buckets);
    to->memory_allocation += WT_STAT_CONN_READ(from, memory_allocation);
    to->memory_free += WT_STAT_CONN_READ(from, memory_free);
    to->memory_grow += WT_STAT_CONN_READ(from, memory_grow);
    to->no_session_sweep_5min += WT_STAT_CONN_READ(from, no_session_sweep_5min);
    to->no_session_sweep_60min += WT_STAT_CONN_READ(from, no_session_sweep_60min);
    to->cond_wait += WT_STAT_CONN_READ(from, cond_wait);
    to->rwlock_read += WT_STAT_CONN_READ(from, rwlock_read);
    to->rwlock_write += WT_STAT_CONN_READ(from, rwlock_write);
    to->fsync_io += WT_STAT_CONN_READ(from, fsync_io);
    to->read_io += WT_STAT_CONN_READ(from, read_io);
    to->write_io += WT_STAT_CONN_READ(from, write_io);
    to->cursor_tree_walk_del_leaf_page_skip +=
      WT_STAT_CONN_READ(from, cursor_tree_walk_del_leaf_page_skip);
    to->cursor_next_skip_total += WT_STAT_CONN_READ(from, cursor_next_skip_total);
    to->cursor_prev_skip_total += WT_STAT_CONN_READ(from, cursor_prev_skip_total);
    to->cursor_skip_hs_cur_position += WT_STAT_CONN_READ(from, cursor_skip_hs_cur_position);
    to->cursor_tree_walk_read_only_del_internal_page_skip +=
      WT_STAT_CONN_READ(from, cursor_tree_walk_read_only_del_internal_page_skip);
    to->cursor_tree_walk_inmem_del_page_skip +=
      WT_STAT_CONN_READ(from, cursor_tree_walk_inmem_del_page_skip);
    to->cursor_tree_walk_ondisk_del_internal_page_skip +=
      WT_STAT_CONN_READ(from, cursor_tree_walk_ondisk_del_internal_page_skip);
    to->cursor_tree_walk_ondisk_del_page_skip +=
      WT_STAT_CONN_READ(from, cursor_tree_walk_ondisk_del_page_skip);
    to->cursor_search_near_prefix_fast_paths +=
      WT_STAT_CONN_READ(from, cursor_search_near_prefix_fast_paths);
    to->cursor_tree_walk_skip_lock_contended +=
      WT_STAT_CONN_READ(from, cursor_tree_walk_skip_lock_contended);
    to->cursor_reposition_failed += WT_STAT_CONN_READ(from, cursor_reposition_failed);
    to->cursor_reposition += WT_STAT_CONN_READ(from, cursor_reposition);
    to->cursor_bulk_count += WT_STAT_CONN_READ(from, cursor_bulk_count);
    to->cursor_cached_count += WT_STAT_CONN_READ(from, cursor_cached_count);
    to->cursor_bound_error += WT_STAT_CONN_READ(from, cursor_bound_error);
    to->cursor_bounds_reset += WT_STAT_CONN_READ(from, cursor_bounds_reset);
    to->cursor_bounds_comparisons += WT_STAT_CONN_READ(from, cursor_bounds_comparisons);
    to->cursor_bounds_next_unpositioned += WT_STAT_CONN_READ(from, cursor_bounds_next_unpositioned);
    to->cursor_bounds_next_early_exit += WT_STAT_CONN_READ(from, cursor_bounds_next_early_exit);
    to->cursor_bounds_prev_unpositioned += WT_STAT_CONN_READ(from, cursor_bounds_prev_unpositioned);
    to->cursor_bounds_prev_early_exit += WT_STAT_CONN_READ(from, cursor_bounds_prev_early_exit);
    to->cursor_bounds_search_early_exit += WT_STAT_CONN_READ(from, cursor_bounds_search_early_exit);
    to->cursor_bounds_search_near_repositioned_cursor +=
      WT_STAT_CONN_READ(from, cursor_bounds_search_near_repositioned_cursor);
    to->cursor_insert_bulk += WT_STAT_CONN_READ(from, cursor_insert_bulk);
    to->cursor_cache_error += WT_STAT_CONN_READ(from, cursor_cache_error);
    to->cursor_cache += WT_STAT_CONN_READ(from, cursor_cache);
    to->cursor_close_error += WT_STAT_CONN_READ(from, cursor_close_error);
    to->cursor_compare_error += WT_STAT_CONN_READ(from, cursor_compare_error);
    to->cursor_create += WT_STAT_CONN_READ(from, cursor_create);
    to->cursor_equals_error += WT_STAT_CONN_READ(from, cursor_equals_error);
    to->cursor_get_key_error += WT_STAT_CONN_READ(from, cursor_get_key_error);
    to->cursor_get_value_error += WT_STAT_CONN_READ(from, cursor_get_value_error);
    to->cursor_insert_error += WT_STAT_CONN_READ(from, cursor_insert_error);
    to->cursor_insert_bytes += WT_STAT_CONN_READ(from, cursor_insert_bytes);
    to->cursor_largest_key_error += WT_STAT_CONN_READ(from, cursor_largest_key_error);
    to->cursor_modify += WT_STAT_CONN_READ(from, cursor_modify);
    to->cursor_modify_error += WT_STAT_CONN_READ(from, cursor_modify_error);
    to->cursor_modify_bytes += WT_STAT_CONN_READ(from, cursor_modify_bytes);
    to->cursor_modify_bytes_touch += WT_STAT_CONN_READ(from, cursor_modify_bytes_touch);
    to->cursor_next += WT_STAT_CONN_READ(from, cursor_next);
    to->cursor_next_error += WT_STAT_CONN_READ(from, cursor_next_error);
    to->cursor_next_hs_tombstone += WT_STAT_CONN_READ(from, cursor_next_hs_tombstone);
    to->cursor_next_skip_lt_100 += WT_STAT_CONN_READ(from, cursor_next_skip_lt_100);
    to->cursor_next_skip_ge_100 += WT_STAT_CONN_READ(from, cursor_next_skip_ge_100);
    to->cursor_next_random_error += WT_STAT_CONN_READ(from, cursor_next_random_error);
    to->cursor_next_raw_kv_batch += WT_STAT_CONN_READ(from, cursor_next_raw_kv_batch);
    to->cursor_next_raw_kv_batch_error += WT_STAT_CONN_READ(from, cursor_next_raw_kv_batch_error);
    to->cursor_restart += WT_STAT_CONN_READ(from, cursor_restart);
    to->cursor_prev += WT_STAT_CONN_READ(from, cursor_prev);
    to->cursor_prev_error += WT_STAT_CONN_READ(from, cursor_prev_error);
    to->cursor_prev_hs_tombstone += WT_STAT_CONN_READ(from, cursor_prev_hs_tombstone);
    to->cursor_prev_skip_ge_100 += WT_STAT_CONN_READ(from, cursor_prev_skip_ge_100);
    to->cursor_prev_skip_lt_100 += WT_STAT_CONN_READ(from, cursor_prev_skip_lt_100);
    to->cursor_reconfigure_error += WT_STAT_CONN_READ(from, cursor_reconfigure_error);
    to->cursor_remove += WT_STAT_CONN_READ(from, cursor_remove);
    to->cursor_remove_error += WT_STAT_CONN_READ(from, cursor_remove_error);
    to->cursor_remove_bytes += WT_STAT_CONN_READ(from, cursor_remove_bytes);
    to->cursor_reopen_error += WT_STAT_CONN_READ(from, cursor_reopen_error);
    to->cursor_reserve += WT_STAT_CONN_READ(from, cursor_reserve);
    to->cursor_reserve_error += WT_STAT_CONN_READ(from, cursor_reserve_error);
    to->cursor_reset += WT_STAT_CONN_READ(from, cursor_reset);
    to->cursor_reset_error += WT_STAT_CONN_READ(from, cursor_reset_error);
    to->cursor_search += WT_STAT_CONN_READ(from, cursor_search);
    to->cursor_search_error += WT_STAT_CONN_READ(from, cursor_search_error);
    to->cursor_search_hs += WT_STAT_CONN_READ(from, cursor_search_hs);
    to->cursor_search_near += WT_STAT_CONN_READ(from, cursor_search_near);
    to->cursor_search_near_error += WT_STAT_CONN_READ(from, cursor_search_near_error);
    to->cursor_sweep_buckets += WT_STAT_CONN_READ(from, cursor_sweep_buckets);
    to->cursor_sweep_closed += WT_STAT_CONN_READ(from, cursor_sweep_closed);
    to->cursor_sweep_examined += WT_STAT_CONN_READ(from, cursor_sweep_examined);
    to->cursor_sweep += WT_STAT_CONN_READ(from, cursor_sweep);
    to->cursor_truncate += WT_STAT_CONN_READ(from, cursor_truncate);
    to->cursor_truncate_keys_deleted += WT_STAT_CONN_READ(from, cursor_truncate_keys_deleted);
    to->cursor_update += WT_STAT_CONN_READ(from, cursor_update);
    to->cursor_update_error += WT_STAT_CONN_READ(from, cursor_update_error);
    to->cursor_update_bytes += WT_STAT_CONN_READ(from, cursor_update_bytes);
    to->cursor_update_bytes_changed += WT_STAT_CONN_READ(from, cursor_update_bytes_changed);
    to->cursor_write_exceeds_disagg_page_limit +=
      WT_STAT_CONN_READ(from, cursor_write_exceeds_disagg_page_limit);
    to->cursor_reopen += WT_STAT_CONN_READ(from, cursor_reopen);
    to->cursor_insert += WT_STAT_CONN_READ(from, cursor_insert);
    to->cursor_next_raw_kv_batch_allocations +=
      WT_STAT_CONN_READ(from, cursor_next_raw_kv_batch_allocations);
    to->cursor_next_raw_kv_batch_requested +=
      WT_STAT_CONN_READ(from, cursor_next_raw_kv_batch_requested);
    to->cursor_next_raw_kv_batch_result += WT_STAT_CONN_READ(from, cursor_next_raw_kv_batch_result);
    to->cursor_open_count += WT_STAT_CONN_READ(from, cursor_open_count);
    to->cursor_open_time_user_usecs += WT_STAT_CONN_READ(from, cursor_open_time_user_usecs);
    to->cursor_open_time_internal_usecs += WT_STAT_CONN_READ(from, cursor_open_time_internal_usecs);
    to->cursor_truncate_fast_delete_fallback_in_memory +=
      WT_STAT_CONN_READ(from, cursor_truncate_fast_delete_fallback_in_memory);
    to->cursor_truncate_fast_delete_fallback_pages +=
      WT_STAT_CONN_READ(from, cursor_truncate_fast_delete_fallback_pages);
    to->cursor_truncate_fast_delete_pages +=
      WT_STAT_CONN_READ(from, cursor_truncate_fast_delete_pages);
    to->cursor_truncate_fast_delete_pages_skipped_already_deleted +=
      WT_STAT_CONN_READ(from, cursor_truncate_fast_delete_pages_skipped_already_deleted);
    to->cursor_truncate_internal_bytes_dirtied +=
      WT_STAT_CONN_READ(from, cursor_truncate_internal_bytes_dirtied);
    to->cursor_truncate_internal_pages_dirtied +=
      WT_STAT_CONN_READ(from, cursor_truncate_internal_pages_dirtied);
    to->dh_conn_handle_layered_count += WT_STAT_CONN_READ(from, dh_conn_handle_layered_count);
    to->dh_conn_handle_table_count += WT_STAT_CONN_READ(from, dh_conn_handle_table_count);
    to->dh_conn_handle_btree_count += WT_STAT_CONN_READ(from, dh_conn_handle_btree_count);
    to->dh_conn_handle_checkpoint_count += WT_STAT_CONN_READ(from, dh_conn_handle_checkpoint_count);
    to->dh_conn_handle_size += WT_STAT_CONN_READ(from, dh_conn_handle_size);
    to->dh_conn_handle_count += WT_STAT_CONN_READ(from, dh_conn_handle_count);
    to->dh_sweep_ref += WT_STAT_CONN_READ(from, dh_sweep_ref);
    to->dh_sweep_dead_close += WT_STAT_CONN_READ(from, dh_sweep_dead_close);
    to->dh_sweep_remove += WT_STAT_CONN_READ(from, dh_sweep_remove);
    to->dh_sweep_expired_close += WT_STAT_CONN_READ(from, dh_sweep_expired_close);
    to->dh_sweep_ingest_close += WT_STAT_CONN_READ(from, dh_sweep_ingest_close);
    to->dh_sweep_tod += WT_STAT_CONN_READ(from, dh_sweep_tod);
    to->dh_sweeps += WT_STAT_CONN_READ(from, dh_sweeps);
    to->dh_sweep_skip_ckpt += WT_STAT_CONN_READ(from, dh_sweep_skip_ckpt);
    to->dh_session_handles += WT_STAT_CONN_READ(from, dh_session_handles);
    to->dh_session_sweeps += WT_STAT_CONN_READ(from, dh_session_sweeps);
    to->disagg_abandon_checkpoint_failed +=
      WT_STAT_CONN_READ(from, disagg_abandon_checkpoint_failed);
    to->disagg_abandon_checkpoint_succeed +=
      WT_STAT_CONN_READ(from, disagg_abandon_checkpoint_succeed);
    to->disagg_apply_checkpoint_meta_time +=
      WT_STAT_CONN_READ(from, disagg_apply_checkpoint_meta_time);
    to->disagg_checkpoint_storage_compatible_version +=
      WT_STAT_CONN_READ(from, disagg_checkpoint_storage_compatible_version);
    to->disagg_checkpoint_binary_compatible_version +=
      WT_STAT_CONN_READ(from, disagg_checkpoint_binary_compatible_version);
    to->disagg_checkpoint_storage_version +=
      WT_STAT_CONN_READ(from, disagg_checkpoint_storage_version);
    to->disagg_checkpoint_binary_version +=
      WT_STAT_CONN_READ(from, disagg_checkpoint_binary_version);
    to->disagg_checkpoint_defer += WT_STAT_CONN_READ(from, disagg_checkpoint_defer);
    to->disagg_victim_cache_cold_not_cached +=
      WT_STAT_CONN_READ(from, disagg_victim_cache_cold_not_cached);
    to->disagg_conn_reconfig += WT_STAT_CONN_READ(from, disagg_conn_reconfig);
    to->disagg_database_size += WT_STAT_CONN_READ(from, disagg_database_size);
    to->disagg_drop_refused_unpublished_data +=
      WT_STAT_CONN_READ(from, disagg_drop_refused_unpublished_data);
    to->disagg_pick_up_file_meta_updated +=
      WT_STAT_CONN_READ(from, disagg_pick_up_file_meta_updated);
    to->disagg_victim_cache_put_failures +=
      WT_STAT_CONN_READ(from, disagg_victim_cache_put_failures);
    to->disagg_ingest_create_on_open += WT_STAT_CONN_READ(from, disagg_ingest_create_on_open);
    to->disagg_ingest_stable_tombstone_stripped +=
      WT_STAT_CONN_READ(from, disagg_ingest_stable_tombstone_stripped);
    to->disagg_victim_cache_put_time_max +=
      WT_STAT_CONN_READ(from, disagg_victim_cache_put_time_max);
    to->disagg_checkpoint_meta_lsn += WT_STAT_CONN_READ(from, disagg_checkpoint_meta_lsn);
    to->disagg_checkpoint_delivered_lsn += WT_STAT_CONN_READ(from, disagg_checkpoint_delivered_lsn);
    to->disagg_pick_up_file_meta_inserted +=
      WT_STAT_CONN_READ(from, disagg_pick_up_file_meta_inserted);
    to->disagg_schema_awaiting_checkpoint_oldest +=
      WT_STAT_CONN_READ(from, disagg_schema_awaiting_checkpoint_oldest);
    to->disagg_schema_awaiting_publish_oldest +=
      WT_STAT_CONN_READ(from, disagg_schema_awaiting_publish_oldest);
    to->disagg_victim_cache_puts += WT_STAT_CONN_READ(from, disagg_victim_cache_puts);
    to->disagg_victim_cache_app_thread_puts +=
      WT_STAT_CONN_READ(from, disagg_victim_cache_app_thread_puts);
    to->disagg_pick_up_checkpoint_time += WT_STAT_CONN_READ(from, disagg_pick_up_checkpoint_time);
    to->disagg_pick_up_checkpoint_time_startup +=
      WT_STAT_CONN_READ(from, disagg_pick_up_checkpoint_time_startup);
    to->disagg_role_leader += WT_STAT_CONN_READ(from, disagg_role_leader);
    to->disagg_schema_awaiting_checkpoint +=
      WT_STAT_CONN_READ(from, disagg_schema_awaiting_checkpoint);
    to->disagg_schema_awaiting_publish += WT_STAT_CONN_READ(from, disagg_schema_awaiting_publish);
    to->disagg_snapshot_rebuild += WT_STAT_CONN_READ(from, disagg_snapshot_rebuild);
    to->disagg_stable_tombstone_encoding +=
      WT_STAT_CONN_READ(from, disagg_stable_tombstone_encoding);
    to->disagg_step_down_in_progress += WT_STAT_CONN_READ(from, disagg_step_down_in_progress);
    to->disagg_step_down_time += WT_STAT_CONN_READ(from, disagg_step_down_time);
    to->disagg_step_down_attempted += WT_STAT_CONN_READ(from, disagg_step_down_attempted);
    to->disagg_step_down_completed += WT_STAT_CONN_READ(from, disagg_step_down_completed);
    to->disagg_step_up_checkpoint_restart_time +=
      WT_STAT_CONN_READ(from, disagg_step_up_checkpoint_restart_time);
    to->disagg_step_up_deferred_pickup_retries +=
      WT_STAT_CONN_READ(from, disagg_step_up_deferred_pickup_retries);
    to->disagg_step_up_deferred_pickup_retry_time +=
      WT_STAT_CONN_READ(from, disagg_step_up_deferred_pickup_retry_time);
    to->disagg_step_up_in_progress += WT_STAT_CONN_READ(from, disagg_step_up_in_progress);
    to->disagg_step_up_clear_ingest_retry +=
      WT_STAT_CONN_READ(from, disagg_step_up_clear_ingest_retry);
    to->disagg_step_up_ingest_drain_bytes +=
      WT_STAT_CONN_READ(from, disagg_step_up_ingest_drain_bytes);
    to->disagg_step_up_ingest_drain_orphan_remove +=
      WT_STAT_CONN_READ(from, disagg_step_up_ingest_drain_orphan_remove);
    to->disagg_step_up_ingest_drain_time +=
      WT_STAT_CONN_READ(from, disagg_step_up_ingest_drain_time);
    to->disagg_step_up_ingest_tables_drained +=
      WT_STAT_CONN_READ(from, disagg_step_up_ingest_tables_drained);
    to->disagg_step_up_missing_stable_create_time +=
      WT_STAT_CONN_READ(from, disagg_step_up_missing_stable_create_time);
    to->disagg_step_up_missing_stable_tables_created +=
      WT_STAT_CONN_READ(from, disagg_step_up_missing_stable_tables_created);
    to->disagg_step_up_time += WT_STAT_CONN_READ(from, disagg_step_up_time);
    to->disagg_step_down_window_creates += WT_STAT_CONN_READ(from, disagg_step_down_window_creates);
    to->disagg_victim_cache_app_thread_put_time +=
      WT_STAT_CONN_READ(from, disagg_victim_cache_app_thread_put_time);
    to->disagg_victim_cache_put_time += WT_STAT_CONN_READ(from, disagg_victim_cache_put_time);
    to->disagg_ingest_create_on_open_time +=
      WT_STAT_CONN_READ(from, disagg_ingest_create_on_open_time);
    to->disagg_checkpoint_defer_adopt_wait +=
      WT_STAT_CONN_READ(from, disagg_checkpoint_defer_adopt_wait);
    to->disagg_schema_canceled += WT_STAT_CONN_READ(from, disagg_schema_canceled);
    to->layered_curs_insert += WT_STAT_CONN_READ(from, layered_curs_insert);
    to->layered_curs_modify += WT_STAT_CONN_READ(from, layered_curs_modify);
    to->layered_curs_next += WT_STAT_CONN_READ(from, layered_curs_next);
    to->layered_curs_next_ingest += WT_STAT_CONN_READ(from, layered_curs_next_ingest);
    to->layered_curs_next_stable += WT_STAT_CONN_READ(from, layered_curs_next_stable);
    to->layered_curs_open_stable += WT_STAT_CONN_READ(from, layered_curs_open_stable);
    to->layered_curs_prev += WT_STAT_CONN_READ(from, layered_curs_prev);
    to->layered_curs_prev_ingest += WT_STAT_CONN_READ(from, layered_curs_prev_ingest);
    to->layered_curs_prev_stable += WT_STAT_CONN_READ(from, layered_curs_prev_stable);
    to->layered_curs_remove += WT_STAT_CONN_READ(from, layered_curs_remove);
    to->layered_curs_reopen_stable += WT_STAT_CONN_READ(from, layered_curs_reopen_stable);
    to->layered_curs_search_near += WT_STAT_CONN_READ(from, layered_curs_search_near);
    to->layered_curs_search_near_ingest += WT_STAT_CONN_READ(from, layered_curs_search_near_ingest);
    to->layered_curs_search_near_stable += WT_STAT_CONN_READ(from, layered_curs_search_near_stable);
    to->layered_curs_search += WT_STAT_CONN_READ(from, layered_curs_search);
    to->layered_curs_search_ingest += WT_STAT_CONN_READ(from, layered_curs_search_ingest);
    to->layered_curs_search_stable += WT_STAT_CONN_READ(from, layered_curs_search_stable);
    to->layered_curs_open_stable_ckpt_pickup_race +=
      WT_STAT_CONN_READ(from, layered_curs_open_stable_ckpt_pickup_race);
    to->layered_curs_open_stable_refused +=
      WT_STAT_CONN_READ(from, layered_curs_open_stable_refused);
    to->layered_curs_open_stable_stepdown_race +=
      WT_STAT_CONN_READ(from, layered_curs_open_stable_stepdown_race);
    to->layered_curs_update += WT_STAT_CONN_READ(from, layered_curs_update);
    to->layered_curs_restore_walk += WT_STAT_CONN_READ(from, layered_curs_restore_walk);
    to->layered_stable_live_open_refused +=
      WT_STAT_CONN_READ(from, layered_stable_live_open_refused);
    to->layered_curs_stable_value_tombstone_prefix +=
      WT_STAT_CONN_READ(from, layered_curs_stable_value_tombstone_prefix);
    to->layered_curs_stable_value_tombstone_suffix +=
      WT_STAT_CONN_READ(from, layered_curs_stable_value_tombstone_suffix);
    to->layered_curs_stable_value_tombstone +=
      WT_STAT_CONN_READ(from, layered_curs_stable_value_tombstone);
    to->layered_curs_stable_value_tombstone_x3 +=
      WT_STAT_CONN_READ(from, layered_curs_stable_value_tombstone_x3);
    to->layered_table_manager_checkpoints +=
      WT_STAT_CONN_READ(from, layered_table_manager_checkpoints);
    to->layered_curs_blind_remove_follower +=
      WT_STAT_CONN_READ(from, layered_curs_blind_remove_follower);
    to->layered_curs_blind_remove_ingest_deleted +=
      WT_STAT_CONN_READ(from, layered_curs_blind_remove_ingest_deleted);
    to->layered_table_manager_checkpoints_disagg_pick_up_failed +=
      WT_STAT_CONN_READ(from, layered_table_manager_checkpoints_disagg_pick_up_failed);
    to->layered_table_manager_checkpoints_disagg_pick_up_succeed +=
      WT_STAT_CONN_READ(from, layered_table_manager_checkpoints_disagg_pick_up_succeed);
    to->layered_truncate_ingest_tombstones_written +=
      WT_STAT_CONN_READ(from, layered_truncate_ingest_tombstones_written);
    to->layered_table_manager_logops_applied +=
      WT_STAT_CONN_READ(from, layered_table_manager_logops_applied);
    to->layered_table_manager_logops_skipped +=
      WT_STAT_CONN_READ(from, layered_table_manager_logops_skipped);
    to->layered_table_manager_skip_lsn += WT_STAT_CONN_READ(from, layered_table_manager_skip_lsn);
    to->layered_table_manager_checkpoints_disagg_pick_up_follower +=
      WT_STAT_CONN_READ(from, layered_table_manager_checkpoints_disagg_pick_up_follower);
    to->layered_table_manager_tables += WT_STAT_CONN_READ(from, layered_table_manager_tables);
    to->layered_truncate_list_search_calls +=
      WT_STAT_CONN_READ(from, layered_truncate_list_search_calls);
    to->layered_truncate_list_gc_runs += WT_STAT_CONN_READ(from, layered_truncate_list_gc_runs);
    to->layered_truncate_list_gc_entries_removed +=
      WT_STAT_CONN_READ(from, layered_truncate_list_gc_entries_removed);
    to->layered_truncate_list_search_entries_walked +=
      WT_STAT_CONN_READ(from, layered_truncate_list_search_entries_walked);
    to->layered_truncate_list_gc_entries_examined +=
      WT_STAT_CONN_READ(from, layered_truncate_list_gc_entries_examined);
    to->layered_truncate_list_entries_inserted +=
      WT_STAT_CONN_READ(from, layered_truncate_list_entries_inserted);
    to->layered_truncate_list_clear_entries_removed +=
      WT_STAT_CONN_READ(from, layered_truncate_list_clear_entries_removed);
    to->layered_truncate_list_rollback_entries_removed +=
      WT_STAT_CONN_READ(from, layered_truncate_list_rollback_entries_removed);
    to->layered_truncate_list_search_hits +=
      WT_STAT_CONN_READ(from, layered_truncate_list_search_hits);
    to->layered_truncate_list_search_misses +=
      WT_STAT_CONN_READ(from, layered_truncate_list_search_misses);
    to->layered_truncate_list_write_conflicts +=
      WT_STAT_CONN_READ(from, layered_truncate_list_write_conflicts);
    to->live_restore_bytes_copied += WT_STAT_CONN_READ(from, live_restore_bytes_copied);
    to->live_restore_work_remaining += WT_STAT_CONN_READ(from, live_restore_work_remaining);
    to->live_restore_source_read_count += WT_STAT_CONN_READ(from, live_restore_source_read_count);
    to->live_restore_hist_source_read_latency_lt2 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_lt2);
    to->live_restore_hist_source_read_latency_lt5 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_lt5);
    to->live_restore_hist_source_read_latency_lt10 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_lt10);
    to->live_restore_hist_source_read_latency_lt50 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_lt50);
    to->live_restore_hist_source_read_latency_lt100 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_lt100);
    to->live_restore_hist_source_read_latency_lt250 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_lt250);
    to->live_restore_hist_source_read_latency_lt500 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_lt500);
    to->live_restore_hist_source_read_latency_lt1000 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_lt1000);
    to->live_restore_hist_source_read_latency_gt1000 +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_gt1000);
    to->live_restore_hist_source_read_latency_total_msecs +=
      WT_STAT_CONN_READ(from, live_restore_hist_source_read_latency_total_msecs);
    to->live_restore_state += WT_STAT_CONN_READ(from, live_restore_state);
    to->read_reject_count += WT_STAT_CONN_READ(from, read_reject_count);
    to->write_reject_count += WT_STAT_CONN_READ(from, write_reject_count);
    to->read_load += WT_STAT_CONN_READ(from, read_load);
    to->write_load += WT_STAT_CONN_READ(from, write_load);
    to->lock_btree_page_count += WT_STAT_CONN_READ(from, lock_btree_page_count);
    to->lock_btree_page_wait_application +=
      WT_STAT_CONN_READ(from, lock_btree_page_wait_application);
    to->lock_btree_page_wait_internal += WT_STAT_CONN_READ(from, lock_btree_page_wait_internal);
    to->lock_checkpoint_count += WT_STAT_CONN_READ(from, lock_checkpoint_count);
    to->lock_checkpoint_wait_application +=
      WT_STAT_CONN_READ(from, lock_checkpoint_wait_application);
    to->lock_checkpoint_wait_internal += WT_STAT_CONN_READ(from, lock_checkpoint_wait_internal);
    to->lock_dhandle_wait_application += WT_STAT_CONN_READ(from, lock_dhandle_wait_application);
    to->lock_dhandle_wait_internal += WT_STAT_CONN_READ(from, lock_dhandle_wait_internal);
    to->lock_dhandle_read_count += WT_STAT_CONN_READ(from, lock_dhandle_read_count);
    to->lock_dhandle_write_count += WT_STAT_CONN_READ(from, lock_dhandle_write_count);
    to->lock_metadata_count += WT_STAT_CONN_READ(from, lock_metadata_count);
    to->lock_metadata_wait_application += WT_STAT_CONN_READ(from, lock_metadata_wait_application);
    to->lock_metadata_wait_internal += WT_STAT_CONN_READ(from, lock_metadata_wait_internal);
    to->lock_schema_count += WT_STAT_CONN_READ(from, lock_schema_count);
    to->lock_schema_wait_application += WT_STAT_CONN_READ(from, lock_schema_wait_application);
    to->lock_schema_wait_internal += WT_STAT_CONN_READ(from, lock_schema_wait_internal);
    to->lock_table_wait_application += WT_STAT_CONN_READ(from, lock_table_wait_application);
    to->lock_table_wait_internal += WT_STAT_CONN_READ(from, lock_table_wait_internal);
    to->lock_table_read_count += WT_STAT_CONN_READ(from, lock_table_read_count);
    to->lock_table_write_count += WT_STAT_CONN_READ(from, lock_table_write_count);
    to->lock_truncate_list_wait_application +=
      WT_STAT_CONN_READ(from, lock_truncate_list_wait_application);
    to->lock_truncate_list_wait_internal +=
      WT_STAT_CONN_READ(from, lock_truncate_list_wait_internal);
    to->lock_truncate_list_read_count += WT_STAT_CONN_READ(from, lock_truncate_list_read_count);
    to->lock_truncate_list_write_count += WT_STAT_CONN_READ(from, lock_truncate_list_write_count);
    to->lock_txn_global_wait_application +=
      WT_STAT_CONN_READ(from, lock_txn_global_wait_application);
    to->lock_txn_global_wait_internal += WT_STAT_CONN_READ(from, lock_txn_global_wait_internal);
    to->lock_txn_global_read_count += WT_STAT_CONN_READ(from, lock_txn_global_read_count);
    to->lock_txn_global_write_count += WT_STAT_CONN_READ(from, lock_txn_global_write_count);
    to->log_slot_switch_busy += WT_STAT_CONN_READ(from, log_slot_switch_busy);
    to->log_force_remove_sleep += WT_STAT_CONN_READ(from, log_force_remove_sleep);
    to->log_bytes_payload += WT_STAT_CONN_READ(from, log_bytes_payload);
    to->log_bytes_written += WT_STAT_CONN_READ(from, log_bytes_written);
    to->log_zero_fills += WT_STAT_CONN_READ(from, log_zero_fills);
    to->log_flush += WT_STAT_CONN_READ(from, log_flush);
    to->log_force_write += WT_STAT_CONN_READ(from, log_force_write);
    to->log_force_write_skip += WT_STAT_CONN_READ(from, log_force_write_skip);
    to->log_compress_writes += WT_STAT_CONN_READ(from, log_compress_writes);
    to->log_compress_write_fails += WT_STAT_CONN_READ(from, log_compress_write_fails);
    to->log_compress_small += WT_STAT_CONN_READ(from, log_compress_small);
    to->log_release_write_lsn += WT_STAT_CONN_READ(from, log_release_write_lsn);
    to->log_scans += WT_STAT_CONN_READ(from, log_scans);
    to->log_scan_rereads += WT_STAT_CONN_READ(from, log_scan_rereads);
    to->log_write_lsn += WT_STAT_CONN_READ(from, log_write_lsn);
    to->log_write_lsn_skip += WT_STAT_CONN_READ(from, log_write_lsn_skip);
    to->log_sync += WT_STAT_CONN_READ(from, log_sync);
    to->log_sync_duration += WT_STAT_CONN_READ(from, log_sync_duration);
    to->log_sync_dir += WT_STAT_CONN_READ(from, log_sync_dir);
    to->log_sync_dir_duration += WT_STAT_CONN_READ(from, log_sync_dir_duration);
    to->log_writes += WT_STAT_CONN_READ(from, log_writes);
    to->log_slot_consolidated += WT_STAT_CONN_READ(from, log_slot_consolidated);
    to->log_max_filesize += WT_STAT_CONN_READ(from, log_max_filesize);
    to->log_prealloc_max += WT_STAT_CONN_READ(from, log_prealloc_max);
    to->log_prealloc_missed += WT_STAT_CONN_READ(from, log_prealloc_missed);
    to->log_prealloc_files += WT_STAT_CONN_READ(from, log_prealloc_files);
    to->log_prealloc_used += WT_STAT_CONN_READ(from, log_prealloc_used);
    to->log_scan_records += WT_STAT_CONN_READ(from, log_scan_records);
    to->log_slot_close_race += WT_STAT_CONN_READ(from, log_slot_close_race);
    to->log_slot_close_unbuf += WT_STAT_CONN_READ(from, log_slot_close_unbuf);
    to->log_slot_closes += WT_STAT_CONN_READ(from, log_slot_closes);
    to->log_slot_races += WT_STAT_CONN_READ(from, log_slot_races);
    to->log_slot_yield_race += WT_STAT_CONN_READ(from, log_slot_yield_race);
    to->log_slot_immediate += WT_STAT_CONN_READ(from, log_slot_immediate);
    to->log_slot_yield_close += WT_STAT_CONN_READ(from, log_slot_yield_close);
    to->log_slot_yield_sleep += WT_STAT_CONN_READ(from, log_slot_yield_sleep);
    to->log_slot_yield += WT_STAT_CONN_READ(from, log_slot_yield);
    to->log_slot_active_closed += WT_STAT_CONN_READ(from, log_slot_active_closed);
    to->log_slot_yield_duration += WT_STAT_CONN_READ(from, log_slot_yield_duration);
    to->log_slot_no_free_slots += WT_STAT_CONN_READ(from, log_slot_no_free_slots);
    to->log_slot_unbuffered += WT_STAT_CONN_READ(from, log_slot_unbuffered);
    to->log_compress_mem += WT_STAT_CONN_READ(from, log_compress_mem);
    to->log_buffer_size += WT_STAT_CONN_READ(from, log_buffer_size);
    to->log_compress_len += WT_STAT_CONN_READ(from, log_compress_len);
    to->log_slot_coalesced += WT_STAT_CONN_READ(from, log_slot_coalesced);
    to->log_close_yields += WT_STAT_CONN_READ(from, log_close_yields);
    to->perf_hist_bmread_latency_lt2 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_lt2);
    to->perf_hist_bmread_latency_lt5 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_lt5);
    to->perf_hist_bmread_latency_lt10 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_lt10);
    to->perf_hist_bmread_latency_lt50 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_lt50);
    to->perf_hist_bmread_latency_lt100 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_lt100);
    to->perf_hist_bmread_latency_lt250 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_lt250);
    to->perf_hist_bmread_latency_lt500 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_lt500);
    to->perf_hist_bmread_latency_lt1000 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_lt1000);
    to->perf_hist_bmread_latency_gt1000 += WT_STAT_CONN_READ(from, perf_hist_bmread_latency_gt1000);
    to->perf_hist_bmread_latency_total_msecs +=
      WT_STAT_CONN_READ(from, perf_hist_bmread_latency_total_msecs);
    to->perf_hist_bmwrite_latency_lt2 += WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_lt2);
    to->perf_hist_bmwrite_latency_lt5 += WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_lt5);
    to->perf_hist_bmwrite_latency_lt10 += WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_lt10);
    to->perf_hist_bmwrite_latency_lt50 += WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_lt50);
    to->perf_hist_bmwrite_latency_lt100 += WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_lt100);
    to->perf_hist_bmwrite_latency_lt250 += WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_lt250);
    to->perf_hist_bmwrite_latency_lt500 += WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_lt500);
    to->perf_hist_bmwrite_latency_lt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_lt1000);
    to->perf_hist_bmwrite_latency_gt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_gt1000);
    to->perf_hist_bmwrite_latency_total_msecs +=
      WT_STAT_CONN_READ(from, perf_hist_bmwrite_latency_total_msecs);
    to->perf_hist_disaggbmread_latency_lt100 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_lt100);
    to->perf_hist_disaggbmread_latency_lt250 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_lt250);
    to->perf_hist_disaggbmread_latency_lt500 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_lt500);
    to->perf_hist_disaggbmread_latency_lt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_lt1000);
    to->perf_hist_disaggbmread_latency_lt2500 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_lt2500);
    to->perf_hist_disaggbmread_latency_lt5000 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_lt5000);
    to->perf_hist_disaggbmread_latency_lt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_lt10000);
    to->perf_hist_disaggbmread_latency_gt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_gt10000);
    to->perf_hist_disaggbmread_latency_total_usecs +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmread_latency_total_usecs);
    to->perf_hist_disaggbmwrite_latency_lt100 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_lt100);
    to->perf_hist_disaggbmwrite_latency_lt250 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_lt250);
    to->perf_hist_disaggbmwrite_latency_lt500 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_lt500);
    to->perf_hist_disaggbmwrite_latency_lt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_lt1000);
    to->perf_hist_disaggbmwrite_latency_lt2500 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_lt2500);
    to->perf_hist_disaggbmwrite_latency_lt5000 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_lt5000);
    to->perf_hist_disaggbmwrite_latency_lt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_lt10000);
    to->perf_hist_disaggbmwrite_latency_gt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_gt10000);
    to->perf_hist_disaggbmwrite_latency_total_usecs +=
      WT_STAT_CONN_READ(from, perf_hist_disaggbmwrite_latency_total_usecs);
    to->perf_hist_fsread_latency_lt2 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_lt2);
    to->perf_hist_fsread_latency_lt5 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_lt5);
    to->perf_hist_fsread_latency_lt10 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_lt10);
    to->perf_hist_fsread_latency_lt50 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_lt50);
    to->perf_hist_fsread_latency_lt100 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_lt100);
    to->perf_hist_fsread_latency_lt250 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_lt250);
    to->perf_hist_fsread_latency_lt500 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_lt500);
    to->perf_hist_fsread_latency_lt1000 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_lt1000);
    to->perf_hist_fsread_latency_gt1000 += WT_STAT_CONN_READ(from, perf_hist_fsread_latency_gt1000);
    to->perf_hist_fsread_latency_total_msecs +=
      WT_STAT_CONN_READ(from, perf_hist_fsread_latency_total_msecs);
    to->perf_hist_fswrite_latency_lt2 += WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_lt2);
    to->perf_hist_fswrite_latency_lt5 += WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_lt5);
    to->perf_hist_fswrite_latency_lt10 += WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_lt10);
    to->perf_hist_fswrite_latency_lt50 += WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_lt50);
    to->perf_hist_fswrite_latency_lt100 += WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_lt100);
    to->perf_hist_fswrite_latency_lt250 += WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_lt250);
    to->perf_hist_fswrite_latency_lt500 += WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_lt500);
    to->perf_hist_fswrite_latency_lt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_lt1000);
    to->perf_hist_fswrite_latency_gt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_gt1000);
    to->perf_hist_fswrite_latency_total_msecs +=
      WT_STAT_CONN_READ(from, perf_hist_fswrite_latency_total_msecs);
    to->perf_hist_internal_reconstruct_latency_lt100 +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_lt100);
    to->perf_hist_internal_reconstruct_latency_lt250 +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_lt250);
    to->perf_hist_internal_reconstruct_latency_lt500 +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_lt500);
    to->perf_hist_internal_reconstruct_latency_lt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_lt1000);
    to->perf_hist_internal_reconstruct_latency_lt2500 +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_lt2500);
    to->perf_hist_internal_reconstruct_latency_lt5000 +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_lt5000);
    to->perf_hist_internal_reconstruct_latency_lt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_lt10000);
    to->perf_hist_internal_reconstruct_latency_gt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_gt10000);
    to->perf_hist_internal_reconstruct_latency_total_usecs +=
      WT_STAT_CONN_READ(from, perf_hist_internal_reconstruct_latency_total_usecs);
    to->perf_hist_leaf_reconstruct_latency_lt100 +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_lt100);
    to->perf_hist_leaf_reconstruct_latency_lt250 +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_lt250);
    to->perf_hist_leaf_reconstruct_latency_lt500 +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_lt500);
    to->perf_hist_leaf_reconstruct_latency_lt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_lt1000);
    to->perf_hist_leaf_reconstruct_latency_lt2500 +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_lt2500);
    to->perf_hist_leaf_reconstruct_latency_lt5000 +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_lt5000);
    to->perf_hist_leaf_reconstruct_latency_lt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_lt10000);
    to->perf_hist_leaf_reconstruct_latency_gt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_gt10000);
    to->perf_hist_leaf_reconstruct_latency_total_usecs +=
      WT_STAT_CONN_READ(from, perf_hist_leaf_reconstruct_latency_total_usecs);
    to->perf_hist_opread_latency_lt100 += WT_STAT_CONN_READ(from, perf_hist_opread_latency_lt100);
    to->perf_hist_opread_latency_lt250 += WT_STAT_CONN_READ(from, perf_hist_opread_latency_lt250);
    to->perf_hist_opread_latency_lt500 += WT_STAT_CONN_READ(from, perf_hist_opread_latency_lt500);
    to->perf_hist_opread_latency_lt1000 += WT_STAT_CONN_READ(from, perf_hist_opread_latency_lt1000);
    to->perf_hist_opread_latency_lt2500 += WT_STAT_CONN_READ(from, perf_hist_opread_latency_lt2500);
    to->perf_hist_opread_latency_lt5000 += WT_STAT_CONN_READ(from, perf_hist_opread_latency_lt5000);
    to->perf_hist_opread_latency_lt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_opread_latency_lt10000);
    to->perf_hist_opread_latency_gt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_opread_latency_gt10000);
    to->perf_hist_opread_latency_total_usecs +=
      WT_STAT_CONN_READ(from, perf_hist_opread_latency_total_usecs);
    to->perf_hist_opwrite_latency_lt100 += WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_lt100);
    to->perf_hist_opwrite_latency_lt250 += WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_lt250);
    to->perf_hist_opwrite_latency_lt500 += WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_lt500);
    to->perf_hist_opwrite_latency_lt1000 +=
      WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_lt1000);
    to->perf_hist_opwrite_latency_lt2500 +=
      WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_lt2500);
    to->perf_hist_opwrite_latency_lt5000 +=
      WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_lt5000);
    to->perf_hist_opwrite_latency_lt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_lt10000);
    to->perf_hist_opwrite_latency_gt10000 +=
      WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_gt10000);
    to->perf_hist_opwrite_latency_total_usecs +=
      WT_STAT_CONN_READ(from, perf_hist_opwrite_latency_total_usecs);
    to->prefetch_skipped_internal_page += WT_STAT_CONN_READ(from, prefetch_skipped_internal_page);
    to->prefetch_skipped_no_flag_set += WT_STAT_CONN_READ(from, prefetch_skipped_no_flag_set);
    to->prefetch_attempts += WT_STAT_CONN_READ(from, prefetch_attempts);
    to->prefetch_skipped_same_ref += WT_STAT_CONN_READ(from, prefetch_skipped_same_ref);
    to->prefetch_disk_one += WT_STAT_CONN_READ(from, prefetch_disk_one);
    to->prefetch_skipped_no_valid_dhandle +=
      WT_STAT_CONN_READ(from, prefetch_skipped_no_valid_dhandle);
    to->prefetch_skipped_disk_read_count +=
      WT_STAT_CONN_READ(from, prefetch_skipped_disk_read_count);
    to->prefetch_skipped_internal_session +=
      WT_STAT_CONN_READ(from, prefetch_skipped_internal_session);
    to->prefetch_skipped_special_handle += WT_STAT_CONN_READ(from, prefetch_skipped_special_handle);
    to->prefetch_skipped_queue_full += WT_STAT_CONN_READ(from, prefetch_skipped_queue_full);
    to->prefetch_pages_fail += WT_STAT_CONN_READ(from, prefetch_pages_fail);
    to->prefetch_pages_queued += WT_STAT_CONN_READ(from, prefetch_pages_queued);
    to->prefetch_pages_read += WT_STAT_CONN_READ(from, prefetch_pages_read);
    to->prefetch_attempts_succeeded += WT_STAT_CONN_READ(from, prefetch_attempts_succeeded);
    to->prefetch_skipped_error_ok += WT_STAT_CONN_READ(from, prefetch_skipped_error_ok);
    to->prefetch_skipped_internal_split_gen +=
      WT_STAT_CONN_READ(from, prefetch_skipped_internal_split_gen);
    to->rec_vlcs_emptied_pages += WT_STAT_CONN_READ(from, rec_vlcs_emptied_pages);
    to->rec_time_window_bytes_ts += WT_STAT_CONN_READ(from, rec_time_window_bytes_ts);
    to->rec_time_window_bytes_txn += WT_STAT_CONN_READ(from, rec_time_window_bytes_txn);
    to->rec_average_internal_page_delta_chain_length +=
      WT_STAT_CONN_READ(from, rec_average_internal_page_delta_chain_length);
    to->rec_average_leaf_page_delta_chain_length +=
      WT_STAT_CONN_READ(from, rec_average_leaf_page_delta_chain_length);
    to->rec_page_mods_le5 += WT_STAT_CONN_READ(from, rec_page_mods_le5);
    to->rec_page_mods_le10 += WT_STAT_CONN_READ(from, rec_page_mods_le10);
    to->rec_page_mods_le20 += WT_STAT_CONN_READ(from, rec_page_mods_le20);
    to->rec_page_mods_le50 += WT_STAT_CONN_READ(from, rec_page_mods_le50);
    to->rec_page_mods_le100 += WT_STAT_CONN_READ(from, rec_page_mods_le100);
    to->rec_page_mods_le200 += WT_STAT_CONN_READ(from, rec_page_mods_le200);
    to->rec_page_mods_le500 += WT_STAT_CONN_READ(from, rec_page_mods_le500);
    to->rec_page_mods_gt500 += WT_STAT_CONN_READ(from, rec_page_mods_gt500);
    to->rec_hs_wrapup_next_prev_calls += WT_STAT_CONN_READ(from, rec_hs_wrapup_next_prev_calls);
    to->rec_deleted_ref_discarded += WT_STAT_CONN_READ(from, rec_deleted_ref_discarded);
    to->rec_free_page_id_due_to_failed_replacement_reconciliation +=
      WT_STAT_CONN_READ(from, rec_free_page_id_due_to_failed_replacement_reconciliation);
    to->rec_page_full_image_internal += WT_STAT_CONN_READ(from, rec_page_full_image_internal);
    to->rec_page_full_image_shared_hs_internal +=
      WT_STAT_CONN_READ(from, rec_page_full_image_shared_hs_internal);
    to->rec_page_full_image_leaf += WT_STAT_CONN_READ(from, rec_page_full_image_leaf);
    to->rec_page_full_image_shared_hs_leaf +=
      WT_STAT_CONN_READ(from, rec_page_full_image_shared_hs_leaf);
    to->rec_ingest_keep_prepare_rollback +=
      WT_STAT_CONN_READ(from, rec_ingest_keep_prepare_rollback);
    to->rec_page_delta_internal_key_deleted +=
      WT_STAT_CONN_READ(from, rec_page_delta_internal_key_deleted);
    to->rec_page_delta_internal_key_updated +=
      WT_STAT_CONN_READ(from, rec_page_delta_internal_key_updated);
    to->rec_page_delta_internal += WT_STAT_CONN_READ(from, rec_page_delta_internal);
    to->rec_page_delta_shared_hs_internal +=
      WT_STAT_CONN_READ(from, rec_page_delta_shared_hs_internal);
    to->rec_multiblock_internal += WT_STAT_CONN_READ(from, rec_multiblock_internal);
    to->rec_page_delta_leaf += WT_STAT_CONN_READ(from, rec_page_delta_leaf);
    to->rec_page_delta_shared_hs_leaf += WT_STAT_CONN_READ(from, rec_page_delta_shared_hs_leaf);
    to->rec_multiblock_leaf += WT_STAT_CONN_READ(from, rec_multiblock_leaf);
    to->rec_overflow_key_leaf += WT_STAT_CONN_READ(from, rec_overflow_key_leaf);
    to->rec_max_internal_page_deltas += WT_STAT_CONN_READ(from, rec_max_internal_page_deltas);
    to->rec_max_leaf_page_deltas += WT_STAT_CONN_READ(from, rec_max_leaf_page_deltas);
    to->rec_maximum_milliseconds += WT_STAT_CONN_READ(from, rec_maximum_milliseconds);
    to->rec_maximum_image_build_milliseconds +=
      WT_STAT_CONN_READ(from, rec_maximum_image_build_milliseconds);
    to->rec_maximum_hs_wrapup_milliseconds +=
      WT_STAT_CONN_READ(from, rec_maximum_hs_wrapup_milliseconds);
    to->rec_ingest_garbage_collection_keys_disk_image +=
      WT_STAT_CONN_READ(from, rec_ingest_garbage_collection_keys_disk_image);
    to->rec_ingest_garbage_collection_keys_update_chain +=
      WT_STAT_CONN_READ(from, rec_ingest_garbage_collection_keys_update_chain);
    to->rec_overflow_value += WT_STAT_CONN_READ(from, rec_overflow_value);
    to->rec_page_delta_rejected_chain_size +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_chain_size);
    to->rec_page_delta_rejected_invalid_page_id +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_invalid_page_id);
    to->rec_page_delta_rejected_max_consecutive_exceeded +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_max_consecutive_exceeded);
    to->rec_page_delta_rejected_multiblock +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_multiblock);
    to->rec_page_delta_rejected_non_single_page +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_non_single_page);
    to->rec_page_delta_rejected_size_threshold +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_size_threshold);
    to->rec_page_delta_rejected_delete_threshold +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_delete_threshold);
    to->rec_page_delta_rejected_zero_entries +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_zero_entries);
    to->rec_page_delta_rejected_build_failed +=
      WT_STAT_CONN_READ(from, rec_page_delta_rejected_build_failed);
    to->rec_pages += WT_STAT_CONN_READ(from, rec_pages);
    to->rec_pages_eviction += WT_STAT_CONN_READ(from, rec_pages_eviction);
    to->rec_pages_size_1MB_to_10MB += WT_STAT_CONN_READ(from, rec_pages_size_1MB_to_10MB);
    to->rec_pages_size_10MB_to_100MB += WT_STAT_CONN_READ(from, rec_pages_size_10MB_to_100MB);
    to->rec_pages_size_100MB_to_1GB += WT_STAT_CONN_READ(from, rec_pages_size_100MB_to_1GB);
    to->rec_pages_size_1GB_plus += WT_STAT_CONN_READ(from, rec_pages_size_1GB_plus);
    to->rec_pages_with_prepare += WT_STAT_CONN_READ(from, rec_pages_with_prepare);
    to->rec_pages_with_ts += WT_STAT_CONN_READ(from, rec_pages_with_ts);
    to->rec_pages_with_txn += WT_STAT_CONN_READ(from, rec_pages_with_txn);
    to->rec_page_delete += WT_STAT_CONN_READ(from, rec_page_delete);
    to->rec_page_delta_eligible += WT_STAT_CONN_READ(from, rec_page_delta_eligible);
    to->rec_time_aggr_newest_start_durable_ts +=
      WT_STAT_CONN_READ(from, rec_time_aggr_newest_start_durable_ts);
    to->rec_time_aggr_newest_stop_durable_ts +=
      WT_STAT_CONN_READ(from, rec_time_aggr_newest_stop_durable_ts);
    to->rec_time_aggr_newest_stop_ts += WT_STAT_CONN_READ(from, rec_time_aggr_newest_stop_ts);
    to->rec_time_aggr_newest_stop_txn += WT_STAT_CONN_READ(from, rec_time_aggr_newest_stop_txn);
    to->rec_time_aggr_newest_txn += WT_STAT_CONN_READ(from, rec_time_aggr_newest_txn);
    to->rec_time_aggr_oldest_start_ts += WT_STAT_CONN_READ(from, rec_time_aggr_oldest_start_ts);
    to->rec_time_aggr_prepared += WT_STAT_CONN_READ(from, rec_time_aggr_prepared);
    to->rec_time_window_pages_prepared += WT_STAT_CONN_READ(from, rec_time_window_pages_prepared);
    to->rec_time_window_pages_durable_start_ts +=
      WT_STAT_CONN_READ(from, rec_time_window_pages_durable_start_ts);
    to->rec_time_window_pages_start_ts += WT_STAT_CONN_READ(from, rec_time_window_pages_start_ts);
    to->rec_time_window_pages_start_txn += WT_STAT_CONN_READ(from, rec_time_window_pages_start_txn);
    to->rec_time_window_pages_durable_stop_ts +=
      WT_STAT_CONN_READ(from, rec_time_window_pages_durable_stop_ts);
    to->rec_time_window_pages_stop_ts += WT_STAT_CONN_READ(from, rec_time_window_pages_stop_ts);
    to->rec_time_window_pages_stop_txn += WT_STAT_CONN_READ(from, rec_time_window_pages_stop_txn);
    to->rec_pages_with_internal_deltas += WT_STAT_CONN_READ(from, rec_pages_with_internal_deltas);
    to->rec_pages_with_leaf_deltas += WT_STAT_CONN_READ(from, rec_pages_with_leaf_deltas);
    to->rec_time_window_prepared += WT_STAT_CONN_READ(from, rec_time_window_prepared);
    to->rec_time_window_durable_start_ts +=
      WT_STAT_CONN_READ(from, rec_time_window_durable_start_ts);
    to->rec_time_window_start_ts += WT_STAT_CONN_READ(from, rec_time_window_start_ts);
    to->rec_time_window_start_txn += WT_STAT_CONN_READ(from, rec_time_window_start_txn);
    to->rec_time_window_durable_stop_ts += WT_STAT_CONN_READ(from, rec_time_window_durable_stop_ts);
    to->rec_time_window_stop_ts += WT_STAT_CONN_READ(from, rec_time_window_stop_ts);
    to->rec_time_window_stop_txn += WT_STAT_CONN_READ(from, rec_time_window_stop_txn);
    to->rec_split_stashed_bytes += WT_STAT_CONN_READ(from, rec_split_stashed_bytes);
    to->rec_split_stashed_objects += WT_STAT_CONN_READ(from, rec_split_stashed_objects);
    to->rec_skip_write += WT_STAT_CONN_READ(from, rec_skip_write);
    to->session_hs_verify_btrees_checked +=
      WT_STAT_CONN_READ(from, session_hs_verify_btrees_checked);
    to->session_open += WT_STAT_CONN_READ(from, session_open);
    to->session_query_ts += WT_STAT_CONN_READ(from, session_query_ts);
    to->session_table_alter_fail += WT_STAT_CONN_READ(from, session_table_alter_fail);
    to->session_table_alter_success += WT_STAT_CONN_READ(from, session_table_alter_success);
    to->session_table_alter_trigger_checkpoint +=
      WT_STAT_CONN_READ(from, session_table_alter_trigger_checkpoint);
    to->session_table_alter_skip += WT_STAT_CONN_READ(from, session_table_alter_skip);
    to->session_table_compact_conflicting_checkpoint +=
      WT_STAT_CONN_READ(from, session_table_compact_conflicting_checkpoint);
    to->session_table_compact_dhandle_success +=
      WT_STAT_CONN_READ(from, session_table_compact_dhandle_success);
    to->session_table_compact_fail += WT_STAT_CONN_READ(from, session_table_compact_fail);
    to->session_table_compact_fail_cache_pressure +=
      WT_STAT_CONN_READ(from, session_table_compact_fail_cache_pressure);
    to->session_table_compact_bytes_rewrite_inmem +=
      WT_STAT_CONN_READ(from, session_table_compact_bytes_rewrite_inmem);
    to->session_table_compact_passes += WT_STAT_CONN_READ(from, session_table_compact_passes);
    to->session_table_compact_eviction += WT_STAT_CONN_READ(from, session_table_compact_eviction);
    to->session_table_compact_running += WT_STAT_CONN_READ(from, session_table_compact_running);
    to->session_table_compact_skipped += WT_STAT_CONN_READ(from, session_table_compact_skipped);
    to->session_table_compact_success += WT_STAT_CONN_READ(from, session_table_compact_success);
    to->session_table_compact_timeout += WT_STAT_CONN_READ(from, session_table_compact_timeout);
    to->session_table_create_fail += WT_STAT_CONN_READ(from, session_table_create_fail);
    to->session_table_create_success += WT_STAT_CONN_READ(from, session_table_create_success);
    to->session_table_create_import_fail +=
      WT_STAT_CONN_READ(from, session_table_create_import_fail);
    to->session_table_create_import_repair +=
      WT_STAT_CONN_READ(from, session_table_create_import_repair);
    to->session_table_create_import_success +=
      WT_STAT_CONN_READ(from, session_table_create_import_success);
    to->session_table_drop_deferred_applied +=
      WT_STAT_CONN_READ(from, session_table_drop_deferred_applied);
    to->session_table_drop_deferred += WT_STAT_CONN_READ(from, session_table_drop_deferred);
    to->session_table_drop_fail += WT_STAT_CONN_READ(from, session_table_drop_fail);
    to->session_table_drop_success += WT_STAT_CONN_READ(from, session_table_drop_success);
    to->session_table_publish_fail += WT_STAT_CONN_READ(from, session_table_publish_fail);
    to->session_table_publish_success += WT_STAT_CONN_READ(from, session_table_publish_success);
    to->session_table_salvage_fail += WT_STAT_CONN_READ(from, session_table_salvage_fail);
    to->session_table_salvage_success += WT_STAT_CONN_READ(from, session_table_salvage_success);
    to->session_table_truncate_fail += WT_STAT_CONN_READ(from, session_table_truncate_fail);
    to->session_table_truncate_success += WT_STAT_CONN_READ(from, session_table_truncate_success);
    to->session_table_verify_fail += WT_STAT_CONN_READ(from, session_table_verify_fail);
    to->session_table_verify_hs_keys_checked +=
      WT_STAT_CONN_READ(from, session_table_verify_hs_keys_checked);
    to->session_table_verify_success += WT_STAT_CONN_READ(from, session_table_verify_success);
    to->thread_fsync_active += WT_STAT_CONN_READ(from, thread_fsync_active);
    to->thread_read_active += WT_STAT_CONN_READ(from, thread_read_active);
    to->thread_write_active += WT_STAT_CONN_READ(from, thread_write_active);
    to->application_evict_checkpoint_snapshot +=
      WT_STAT_CONN_READ(from, application_evict_checkpoint_snapshot);
    to->application_cache_ops += WT_STAT_CONN_READ(from, application_cache_ops);
    to->application_cache_interruptible_ops +=
      WT_STAT_CONN_READ(from, application_cache_interruptible_ops);
    to->application_cache_uninterruptible_ops +=
      WT_STAT_CONN_READ(from, application_cache_uninterruptible_ops);
    to->application_evict_snapshot_refreshed +=
      WT_STAT_CONN_READ(from, application_evict_snapshot_refreshed);
    to->application_cache_time += WT_STAT_CONN_READ(from, application_cache_time);
    to->application_cache_interruptible_time +=
      WT_STAT_CONN_READ(from, application_cache_interruptible_time);
    to->application_cache_uninterruptible_time +=
      WT_STAT_CONN_READ(from, application_cache_uninterruptible_time);
    to->txn_release_blocked += WT_STAT_CONN_READ(from, txn_release_blocked);
    to->dhandle_lock_blocked += WT_STAT_CONN_READ(from, dhandle_lock_blocked);
    to->page_index_slot_ref_blocked += WT_STAT_CONN_READ(from, page_index_slot_ref_blocked);
    to->prepared_transition_blocked_page +=
      WT_STAT_CONN_READ(from, prepared_transition_blocked_page);
    to->page_busy_blocked += WT_STAT_CONN_READ(from, page_busy_blocked);
    to->page_forcible_evict_blocked += WT_STAT_CONN_READ(from, page_forcible_evict_blocked);
    to->page_locked_blocked += WT_STAT_CONN_READ(from, page_locked_blocked);
    to->page_read_blocked += WT_STAT_CONN_READ(from, page_read_blocked);
    to->page_sleep += WT_STAT_CONN_READ(from, page_sleep);
    to->page_del_rollback_blocked += WT_STAT_CONN_READ(from, page_del_rollback_blocked);
    to->child_modify_blocked_page += WT_STAT_CONN_READ(from, child_modify_blocked_page);
    to->page_split_restart += WT_STAT_CONN_READ(from, page_split_restart);
    to->page_read_skip_deleted += WT_STAT_CONN_READ(from, page_read_skip_deleted);
    to->txn_prepared_updates += WT_STAT_CONN_READ(from, txn_prepared_updates);
    to->txn_prepared_updates_committed += WT_STAT_CONN_READ(from, txn_prepared_updates_committed);
    to->txn_prepared_updates_key_repeated +=
      WT_STAT_CONN_READ(from, txn_prepared_updates_key_repeated);
    to->txn_prepared_updates_rolledback += WT_STAT_CONN_READ(from, txn_prepared_updates_rolledback);
    to->txn_read_race_prepare_commit += WT_STAT_CONN_READ(from, txn_read_race_prepare_commit);
    to->txn_read_overflow_remove += WT_STAT_CONN_READ(from, txn_read_overflow_remove);
    to->txn_rollback_oldest_pinned += WT_STAT_CONN_READ(from, txn_rollback_oldest_pinned);
    to->txn_rollback_oldest_id += WT_STAT_CONN_READ(from, txn_rollback_oldest_id);
    to->txn_prepare += WT_STAT_CONN_READ(from, txn_prepare);
    to->txn_prepare_commit += WT_STAT_CONN_READ(from, txn_prepare_commit);
    to->txn_prepare_active += WT_STAT_CONN_READ(from, txn_prepare_active);
    to->txn_prepare_rollback += WT_STAT_CONN_READ(from, txn_prepare_rollback);
    to->txn_query_ts += WT_STAT_CONN_READ(from, txn_query_ts);
    to->txn_read_race_prepare_update += WT_STAT_CONN_READ(from, txn_read_race_prepare_update);
    to->txn_rts_btrees_applied += WT_STAT_CONN_READ(from, txn_rts_btrees_applied);
    to->txn_rts += WT_STAT_CONN_READ(from, txn_rts);
    to->txn_rts_sweep_hs_keys_dryrun += WT_STAT_CONN_READ(from, txn_rts_sweep_hs_keys_dryrun);
    to->txn_rts_hs_stop_older_than_newer_start +=
      WT_STAT_CONN_READ(from, txn_rts_hs_stop_older_than_newer_start);
    to->txn_rts_inconsistent_ckpt += WT_STAT_CONN_READ(from, txn_rts_inconsistent_ckpt);
    to->txn_rts_keys_removed += WT_STAT_CONN_READ(from, txn_rts_keys_removed);
    to->txn_rts_keys_restored += WT_STAT_CONN_READ(from, txn_rts_keys_restored);
    to->txn_rts_keys_removed_dryrun += WT_STAT_CONN_READ(from, txn_rts_keys_removed_dryrun);
    to->txn_rts_keys_restored_dryrun += WT_STAT_CONN_READ(from, txn_rts_keys_restored_dryrun);
    to->txn_rts_pages_visited += WT_STAT_CONN_READ(from, txn_rts_pages_visited);
    to->txn_rts_prepared_fast_truncate_dryrun +=
      WT_STAT_CONN_READ(from, txn_rts_prepared_fast_truncate_dryrun);
    to->txn_rts_hs_restore_tombstones += WT_STAT_CONN_READ(from, txn_rts_hs_restore_tombstones);
    to->txn_rts_hs_restore_updates += WT_STAT_CONN_READ(from, txn_rts_hs_restore_updates);
    to->txn_rts_prepared_fast_truncate += WT_STAT_CONN_READ(from, txn_rts_prepared_fast_truncate);
    to->txn_rts_btrees_skipped += WT_STAT_CONN_READ(from, txn_rts_btrees_skipped);
    to->txn_rts_delete_rle_skipped += WT_STAT_CONN_READ(from, txn_rts_delete_rle_skipped);
    to->txn_rts_stable_rle_skipped += WT_STAT_CONN_READ(from, txn_rts_stable_rle_skipped);
    to->txn_rts_sweep_hs_keys += WT_STAT_CONN_READ(from, txn_rts_sweep_hs_keys);
    to->txn_rts_hs_restore_tombstones_dryrun +=
      WT_STAT_CONN_READ(from, txn_rts_hs_restore_tombstones_dryrun);
    to->txn_rts_tree_walk_skip_pages += WT_STAT_CONN_READ(from, txn_rts_tree_walk_skip_pages);
    to->txn_rts_upd_aborted += WT_STAT_CONN_READ(from, txn_rts_upd_aborted);
    to->txn_rts_hs_restore_updates_dryrun +=
      WT_STAT_CONN_READ(from, txn_rts_hs_restore_updates_dryrun);
    to->txn_rts_hs_removed += WT_STAT_CONN_READ(from, txn_rts_hs_removed);
    to->txn_rts_upd_aborted_dryrun += WT_STAT_CONN_READ(from, txn_rts_upd_aborted_dryrun);
    to->txn_rts_hs_removed_dryrun += WT_STAT_CONN_READ(from, txn_rts_hs_removed_dryrun);
    to->txn_sessions_walked += WT_STAT_CONN_READ(from, txn_sessions_walked);
    to->txn_set_ts += WT_STAT_CONN_READ(from, txn_set_ts);
    to->txn_set_ts_durable += WT_STAT_CONN_READ(from, txn_set_ts_durable);
    to->txn_set_ts_durable_upd += WT_STAT_CONN_READ(from, txn_set_ts_durable_upd);
    to->txn_set_ts_force += WT_STAT_CONN_READ(from, txn_set_ts_force);
    to->txn_set_ts_out_of_order += WT_STAT_CONN_READ(from, txn_set_ts_out_of_order);
    to->txn_set_ts_oldest += WT_STAT_CONN_READ(from, txn_set_ts_oldest);
    to->txn_set_ts_oldest_upd += WT_STAT_CONN_READ(from, txn_set_ts_oldest_upd);
    to->txn_set_ts_stable += WT_STAT_CONN_READ(from, txn_set_ts_stable);
    to->txn_set_ts_stable_disagg_epoch += WT_STAT_CONN_READ(from, txn_set_ts_stable_disagg_epoch);
    to->txn_set_ts_stable_disagg_epoch_upd +=
      WT_STAT_CONN_READ(from, txn_set_ts_stable_disagg_epoch_upd);
    to->txn_set_ts_stable_upd += WT_STAT_CONN_READ(from, txn_set_ts_stable_upd);
    to->txn_stepdown_epoch_set += WT_STAT_CONN_READ(from, txn_stepdown_epoch_set);
    to->txn_stepdown_ts_set += WT_STAT_CONN_READ(from, txn_stepdown_ts_set);
    to->txn_begin += WT_STAT_CONN_READ(from, txn_begin);
    to->txn_hs_ckpt_duration += WT_STAT_CONN_READ(from, txn_hs_ckpt_duration);
    to->txn_global_checkpoint_timestamp += WT_STAT_CONN_READ(from, txn_global_checkpoint_timestamp);
    to->txn_global_durable_timestamp += WT_STAT_CONN_READ(from, txn_global_durable_timestamp);
    to->txn_global_last_checkpoint_schema_epoch +=
      WT_STAT_CONN_READ(from, txn_global_last_checkpoint_schema_epoch);
    to->txn_global_last_running_timestamp +=
      WT_STAT_CONN_READ(from, txn_global_last_running_timestamp);
    to->txn_global_newest_timestamp += WT_STAT_CONN_READ(from, txn_global_newest_timestamp);
    to->txn_global_oldest_timestamp += WT_STAT_CONN_READ(from, txn_global_oldest_timestamp);
    to->txn_global_pinned_timestamp += WT_STAT_CONN_READ(from, txn_global_pinned_timestamp);
    to->txn_global_stable_schema_epoch += WT_STAT_CONN_READ(from, txn_global_stable_schema_epoch);
    to->txn_global_stable_timestamp += WT_STAT_CONN_READ(from, txn_global_stable_timestamp);
    to->txn_global_version_cursor_timestamp +=
      WT_STAT_CONN_READ(from, txn_global_version_cursor_timestamp);
    to->txn_pinned_readers += WT_STAT_CONN_READ(from, txn_pinned_readers);
    to->txn_pinned_range += WT_STAT_CONN_READ(from, txn_pinned_range);
    to->txn_pinned_checkpoint_range += WT_STAT_CONN_READ(from, txn_pinned_checkpoint_range);
    to->txn_pinned_timestamp_lag += WT_STAT_CONN_READ(from, txn_pinned_timestamp_lag);
    to->txn_pinned_timestamp_checkpoint_lag +=
      WT_STAT_CONN_READ(from, txn_pinned_timestamp_checkpoint_lag);
    to->txn_pinned_timestamp_reader_lag += WT_STAT_CONN_READ(from, txn_pinned_timestamp_reader_lag);
    to->txn_pinned_timestamp_oldest += WT_STAT_CONN_READ(from, txn_pinned_timestamp_oldest);
    to->txn_timestamp_oldest_active_read +=
      WT_STAT_CONN_READ(from, txn_timestamp_oldest_active_read);
    to->txn_rollback_to_stable_running += WT_STAT_CONN_READ(from, txn_rollback_to_stable_running);
    to->txn_walk_sessions += WT_STAT_CONN_READ(from, txn_walk_sessions);
    to->txn_commit += WT_STAT_CONN_READ(from, txn_commit);
    to->txn_rollback += WT_STAT_CONN_READ(from, txn_rollback);
    to->txn_rollback_too_large_for_cache +=
      WT_STAT_CONN_READ(from, txn_rollback_too_large_for_cache);
    to->txn_truncate_dirty_cache_rollback +=
      WT_STAT_CONN_READ(from, txn_truncate_dirty_cache_rollback);
    to->txn_update_conflict += WT_STAT_CONN_READ(from, txn_update_conflict);
    to->txn_rollback_stepdown += WT_STAT_CONN_READ(from, txn_rollback_stepdown);
    to->verify_block_addresses += WT_STAT_CONN_READ(from, verify_block_addresses);
    to->verify_btrees += WT_STAT_CONN_READ(from, verify_btrees);
    to->verify_bytes += WT_STAT_CONN_READ(from, verify_bytes);
    to->verify_disagg_bm_time += WT_STAT_CONN_READ(from, verify_disagg_bm_time);
    to->verify_dsk_image_time += WT_STAT_CONN_READ(from, verify_dsk_image_time);
    to->verify_dsk_images += WT_STAT_CONN_READ(from, verify_dsk_images);
    to->verify_hs_keys += WT_STAT_CONN_READ(from, verify_hs_keys);
    to->verify_hs_time += WT_STAT_CONN_READ(from, verify_hs_time);
    to->verify_keys += WT_STAT_CONN_READ(from, verify_keys);
    to->verify_overflow += WT_STAT_CONN_READ(from, verify_overflow);
    to->verify_pages += WT_STAT_CONN_READ(from, verify_pages);
    to->verify_state += WT_STAT_CONN_READ(from, verify_state);
    to->verify_row_key_order_time += WT_STAT_CONN_READ(from, verify_row_key_order_time);
}

static const char *const __stats_session_desc[] = {
  "session: Total number of entries skipped by cursor next calls, excluding history store and "
  "metadata",
  "session: Total number of entries skipped by cursor prev calls, excluding history store and "
  "metadata",
  "session: bytes read into cache",
  "session: bytes written from cache",
  "session: dhandle lock wait time (usecs)",
  "session: dirty bytes from updates in this txn",
  "session: dirty bytes in this txn, from both updates and fast-truncate",
  "session: dirty bytes pinned by fast-truncate in this txn",
  "session: number of updates in this txn",
  "session: page read from disk to cache time (usecs)",
  "session: page write from cache to disk time (usecs)",
  "session: schema lock wait time (usecs)",
  "session: time waiting for cache (usecs)",
  "session: time waiting for cache interruptible eviction (usecs)",
  "session: time waiting for mandatory cache eviction (usecs)",
};

int
__wt_stat_session_desc(WT_CURSOR_STAT *cst, int slot, const char **p)
{
    WT_UNUSED(cst);
    *p = __stats_session_desc[slot];
    return (0);
}

static const int __stats_session_otel_none[] = {
  WT_STAT_SESSION_CURSOR_NEXT_ENTRIES_SKIPPED,
  WT_STAT_SESSION_CURSOR_PREV_ENTRIES_SKIPPED,
  WT_STAT_SESSION_BYTES_READ,
  WT_STAT_SESSION_BYTES_WRITE,
  WT_STAT_SESSION_LOCK_DHANDLE_WAIT,
  WT_STAT_SESSION_TXN_UPDATES_BYTES_DIRTY,
  WT_STAT_SESSION_TXN_BYTES_DIRTY,
  WT_STAT_SESSION_TXN_TRUNCATE_BYTES_DIRTY,
  WT_STAT_SESSION_TXN_UPDATES,
  WT_STAT_SESSION_READ_TIME,
  WT_STAT_SESSION_WRITE_TIME,
  WT_STAT_SESSION_LOCK_SCHEMA_WAIT,
  WT_STAT_SESSION_CACHE_TIME,
  WT_STAT_SESSION_CACHE_TIME_INTERRUPTIBLE,
  WT_STAT_SESSION_CACHE_TIME_MANDATORY,
};

int
__wt_stat_session_otel_keys(uint32_t otel_flag, const int **keysp, u_int *countp)
{
    switch (otel_flag) {
    case WT_STAT_OTEL_COUNTERS:
        *keysp = NULL;
        *countp = 0;
        break;
    case WT_STAT_OTEL_GAUGES:
        *keysp = NULL;
        *countp = 0;
        break;
    case WT_STAT_OTEL_HISTOGRAMS:
        *keysp = NULL;
        *countp = 0;
        break;
    case WT_STAT_OTEL_NONE:
        *keysp = __stats_session_otel_none;
        *countp = WT_ELEMENTS(__stats_session_otel_none);
        break;
    default:
        return (EINVAL);
    }
    return (0);
}

void
__wt_stat_session_init_single(WT_SESSION_STATS *stats)
{
    memset(stats, 0, sizeof(*stats));
}

static void
__stat_session_clear_none(WT_SESSION_STATS *stats)
{
    stats->cursor_next_entries_skipped = 0;
    stats->cursor_prev_entries_skipped = 0;
    stats->bytes_read = 0;
    stats->bytes_write = 0;
    stats->lock_dhandle_wait = 0;
    /* not clearing txn_updates_bytes_dirty */
    /* not clearing txn_bytes_dirty */
    /* not clearing txn_truncate_bytes_dirty */
    /* not clearing txn_updates */
    stats->read_time = 0;
    stats->write_time = 0;
    stats->lock_schema_wait = 0;
    stats->cache_time = 0;
    stats->cache_time_interruptible = 0;
    stats->cache_time_mandatory = 0;
}

void
__wt_stat_session_clear_single(WT_SESSION_STATS *stats, uint32_t otel_flag)
{
    switch (otel_flag) {
    case WT_STAT_OTEL_COUNTERS:
        return;
    case WT_STAT_OTEL_GAUGES:
        return;
    case WT_STAT_OTEL_HISTOGRAMS:
        return;
    case WT_STAT_OTEL_NONE:
        __stat_session_clear_none(stats);
        return;
    default:
        break;
    }

    __stat_session_clear_none(stats);
}
