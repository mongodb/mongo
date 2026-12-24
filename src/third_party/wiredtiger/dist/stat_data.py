#!/usr/bin/env python3

# Auto-generate statistics #defines, with initialization, clear and aggregate
# functions.
#
# NOTE: Statistics reports show individual objects as operations per second.
# All objects where that does not make sense should have the word 'currently'
# or the phrase 'in the cache' in their text description, for example, 'files
# currently open'.
# NOTE: All statistics descriptions must have a prefix string followed by ':'.
#
# Data-source statistics are normally aggregated across the set of underlying
# objects. Additional optional configuration flags are available:
#       cache_walk      Only reported when statistics=cache_walk is set
#       tree_walk       Only reported when statistics=tree_walk is set
#       max_aggregate   Take the maximum value when aggregating statistics
#       no_clear        Value not cleared when statistics cleared
#       no_scale        Don't scale value per second in the logging tool script
#       size            Used by timeseries tool, indicates value is a byte count
#
# The no_clear and no_scale flags are normally always set together (values that
# are maintained over time are normally not scaled per second).
#
# A statistic's OTel type is set with the separate optional otel_type argument, after the flags.
# Exactly one value may be given:
#       otel_counter   Monotonic counter
#       otel_gauge     Point-in-time value that can go up and down
#       otel_histogram Distribution of recorded values
#       otel_none      Not an OTel metric (the default if otel_type is omitted)
#
# An otel_counter cannot have the no_clear flag, as OTel counters must be given in increments.

from operator import attrgetter
import sys

class Stat:
    def __init__(self, name, tag, desc, flags='', otel_type='otel_none'):
        self.name = name
        self.desc = tag + ': ' + desc
        self.flags = flags
        self.otel_type = otel_type

    def __cmp__(self, other):
        return cmp(self.desc.lower(), other.desc.lower())

class AutoCommitStat(Stat):
    prefix = 'autocommit'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, AutoCommitStat.prefix, desc, flags, otel_type)
class BackgroundCompactStat(Stat):
    prefix = 'background-compact'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, BackgroundCompactStat.prefix, desc, flags, otel_type)
class BackupStat(Stat):
    prefix = 'backup'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, BackupStat.prefix, desc, flags, otel_type)
class BlockDisaggStat(Stat):
    prefix = 'block-disagg'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, BlockDisaggStat.prefix, desc, flags, otel_type)
class BlockStat(Stat):
    prefix = 'block-manager'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, BlockStat.prefix, desc, flags, otel_type)
class BtreeStat(Stat):
    prefix = 'btree'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, BtreeStat.prefix, desc, flags, otel_type)
class BtreeSizeStat(Stat):
    prefix = 'btree-size'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, BtreeSizeStat.prefix, desc, flags, otel_type)
class CacheStat(Stat):
    prefix = 'cache'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, CacheStat.prefix, desc, flags, otel_type)
class CapacityStat(Stat):
    prefix = 'capacity'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, CapacityStat.prefix, desc, flags, otel_type)
class CheckpointCleanupStat(Stat):
    prefix = 'checkpoint-cleanup'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, CheckpointCleanupStat.prefix, desc, flags, otel_type)
class CheckpointStat(Stat):
    prefix = 'checkpoint'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, CheckpointStat.prefix, desc, flags, otel_type)
class CompressStat(Stat):
    prefix = 'compression'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, CompressStat.prefix, desc, flags, otel_type)
class ConnStat(Stat):
    prefix = 'connection'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, ConnStat.prefix, desc, flags, otel_type)
class CursorErrorStat(Stat):
    prefix = 'cursor'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, CursorErrorStat.prefix, desc, flags, otel_type)
class CursorStat(Stat):
    prefix = 'cursor'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, CursorStat.prefix, desc, flags, otel_type)
class CursorSweepStat(Stat):
    prefix = 'cursor'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, CursorSweepStat.prefix, desc, flags, otel_type)
class DhandleStat(Stat):
    prefix = 'data-handle'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, DhandleStat.prefix, desc, flags, otel_type)
class DisaggStat(Stat):
    prefix = 'disagg'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, DisaggStat.prefix, desc, flags, otel_type)
class EvictCacheWalkStat(Stat):
    prefix = 'cache_walk'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        flags += ',cache_walk'
        Stat.__init__(self, name, EvictCacheWalkStat.prefix, desc, flags, otel_type)
class EvictStat(Stat):
    prefix = 'cache'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, EvictStat.prefix, desc, flags, otel_type)
class LayeredStat(Stat):
    prefix = 'layered'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, LayeredStat.prefix, desc, flags, otel_type)
class LiveRestoreStat(Stat):
    prefix = 'live-restore'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, LiveRestoreStat.prefix, desc, flags, otel_type)
class LoadControlStat(Stat):
    prefix = 'load-control'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, LoadControlStat.prefix, desc, flags, otel_type)
class LockStat(Stat):
    prefix = 'lock'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, LockStat.prefix, desc, flags, otel_type)
class LogStat(Stat):
    prefix = 'log'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, LogStat.prefix, desc, flags, otel_type)
class SessionStat(Stat):
    prefix = 'session'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, SessionStat.prefix, desc, flags, otel_type)
class PerfHistStat(Stat):
    prefix = 'perf'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, PerfHistStat.prefix, desc, flags, otel_type)
class PrefetchStat(Stat):
    prefix = 'prefetch'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, PrefetchStat.prefix, desc, flags, otel_type)
class RecStat(Stat):
    prefix = 'reconciliation'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, RecStat.prefix, desc, flags, otel_type)
class SessionOpStat(Stat):
    prefix = 'session'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, SessionOpStat.prefix, desc, flags, otel_type)
class ThreadStat(Stat):
    prefix = 'thread-state'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, ThreadStat.prefix, desc, flags, otel_type)
class TxnStat(Stat):
    prefix = 'transaction'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, TxnStat.prefix, desc, flags, otel_type)
class VerifyStat(Stat):
    prefix = 'verify'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, VerifyStat.prefix, desc, flags, otel_type)
class YieldStat(Stat):
    prefix = 'thread-yield'
    def __init__(self, name, desc, flags='', otel_type='otel_none'):
        Stat.__init__(self, name, YieldStat.prefix, desc, flags, otel_type)

##########################################
# CONNECTION statistics
##########################################
conn_stats = [
    ##########################################
    # System statistics
    ##########################################
    ConnStat('btree_open', 'btrees currently open', 'no_clear,no_scale'),
    ConnStat('buckets', 'hash bucket array size general', 'no_clear,no_scale,size'),
    ConnStat('buckets_dh', 'hash bucket array size for data handles', 'no_clear,no_scale,size'),
    ConnStat('cond_auto_wait', 'auto adjusting condition wait calls'),
    ConnStat('cond_auto_wait_reset', 'auto adjusting condition resets'),
    ConnStat('cond_auto_wait_skipped', 'auto adjusting condition wait raced to update timeout and skipped updating'),
    ConnStat('cond_signal_n_broadcast', 'counted condition wakes that fell back to a broadcast'),
    ConnStat('cond_signal_n_signals', 'condition wakes done as individual signals'),
    ConnStat('cond_wait', 'pthread mutex condition wait calls'),
    ConnStat('file_open', 'files currently open', 'no_clear,no_scale'),
    ConnStat('fsync_io', 'total fsync I/Os'),
    ConnStat('memory_allocation', 'memory allocations'),
    ConnStat('memory_free', 'memory frees'),
    ConnStat('memory_grow', 'memory re-allocations'),
    ConnStat('no_session_sweep_5min', 'number of sessions without a sweep for 5+ minutes'),
    ConnStat('no_session_sweep_60min', 'number of sessions without a sweep for 60+ minutes'),
    ConnStat('read_io', 'total read I/Os'),
    ConnStat('rwlock_read', 'pthread mutex shared lock read-lock calls'),
    ConnStat('rwlock_write', 'pthread mutex shared lock write-lock calls'),
    ConnStat('time_travel', 'detected system time went backwards'),
    ConnStat('write_io', 'total write I/Os'),

    ##########################################
    # Background compaction statistics
    ##########################################
    BackgroundCompactStat('background_compact_bytes_recovered', 'background compact recovered bytes', 'no_scale'),
    BackgroundCompactStat('background_compact_ema', 'background compact moving average of bytes rewritten', 'no_scale'),
    BackgroundCompactStat('background_compact_fail', 'background compact failed calls', 'no_scale'),
    BackgroundCompactStat('background_compact_fail_cache_pressure', 'background compact failed calls due to cache pressure', 'no_scale'),
    BackgroundCompactStat('background_compact_files_tracked', 'number of files tracked by background compaction', 'no_scale'),
    BackgroundCompactStat('background_compact_interrupted', 'background compact interrupted', 'no_scale'),
    BackgroundCompactStat('background_compact_running', 'background compact running', 'no_scale'),
    BackgroundCompactStat('background_compact_skipped', 'background compact skipped file, not meeting requirements for compaction', 'no_scale'),
    BackgroundCompactStat('background_compact_skipped_exclude', 'background compact skipped file, it is part of the exclude list', 'no_scale'),
    BackgroundCompactStat('background_compact_skipped_missing_permissions', 'background compact skipped, there is a permissions issue', 'no_scale'),
    BackgroundCompactStat('background_compact_skipped_no_such_file', 'background compact skipped, no such file exists', 'no_scale'),
    BackgroundCompactStat('background_compact_skipped_small_file', 'background compact skipped file, it is smaller than 1MB in size', 'no_scale'),
    BackgroundCompactStat('background_compact_skipped_unsuccessful', 'background compact skipped, last compact was unsuccessful/less successful than average', 'no_scale'),
    BackgroundCompactStat('background_compact_sleep_cache_pressure', 'background compact sleeps due to cache pressure', 'no_scale'),
    BackgroundCompactStat('background_compact_success', 'background compact successful calls', 'no_scale'),
    BackgroundCompactStat('background_compact_timeout', 'background compact timeout', 'no_scale'),

    ##########################################
    # Backup statistics
    ##########################################
    BackupStat('backup_bits_clr', 'backup total bits cleared'),
    BackupStat('backup_blocks', 'total modified incremental blocks'),
    BackupStat('backup_cursor_open', 'backup cursor open', 'no_clear,no_scale'),
    BackupStat('backup_dup_open', 'backup duplicate cursor open', 'no_clear,no_scale'),
    BackupStat('backup_granularity', 'backup granularity size'),
    BackupStat('backup_incremental', 'incremental backup enabled', 'no_clear,no_scale'),
    BackupStat('backup_start', 'opening the backup cursor in progress', 'no_clear,no_scale'),

    ##########################################
    # Block manager statistics
    ##########################################
    BlockStat('block_byte_map_read', 'mapped bytes read', 'size'),
    BlockStat('block_byte_read', 'bytes read', 'size'),
    BlockStat('block_byte_read_intl', 'bytes read for internal pages', 'size'),
    BlockStat('block_byte_read_intl_disk', 'bytes read for internal pages before decompression and decryption', 'size'),
    BlockStat('block_byte_read_leaf', 'bytes read for leaf pages', 'size'),
    BlockStat('block_byte_read_leaf_disk', 'bytes read for leaf pages before decompression and decryption', 'size'),
    BlockStat('block_byte_read_mmap', 'bytes read via memory map API', 'size'),
    BlockStat('block_byte_read_syscall', 'bytes read via system call API', 'size'),
    BlockStat('block_byte_write', 'bytes written', 'size'),
    BlockStat('block_byte_write_checkpoint', 'bytes written for checkpoint', 'size'),
    BlockStat('block_byte_write_compact', 'bytes written by compaction', 'size'),
    BlockStat('block_byte_write_intl', 'bytes written for internal pages before compression and encryption', 'size'),
    BlockStat('block_byte_write_intl_delta_gt100', 'number of internal page deltas written that were greater than the size of the full image'),
    BlockStat('block_byte_write_intl_delta_lt100', 'number of internal page deltas written that were between 80-100 percent the size of the full image'),
    BlockStat('block_byte_write_intl_delta_lt20', 'number of internal page deltas written that were between 0-20 percent the size of the full image'),
    BlockStat('block_byte_write_intl_delta_lt40', 'number of internal page deltas written that were between 20-40 percent the size of the full image'),
    BlockStat('block_byte_write_intl_delta_lt60', 'number of internal page deltas written that were between 40-60 percent the size of the full image'),
    BlockStat('block_byte_write_intl_delta_lt80', 'number of internal page deltas written that were between 60-80 percent the size of the full image'),
    BlockStat('block_byte_write_intl_disk', 'bytes written for internal pages after compression and encryption', 'size'),
    BlockStat('block_byte_write_leaf', 'bytes written for leaf pages before compression and encryption', 'size'),
    BlockStat('block_byte_write_leaf_delta_gt100', 'number of leaf page deltas written that were greater than the size of the full image'),
    BlockStat('block_byte_write_leaf_delta_lt100', 'number of leaf page deltas written that were between 80-100 percent the size of the full image'),
    BlockStat('block_byte_write_leaf_delta_lt20', 'number of leaf page deltas written that were between 0-20 percent the size of the full image'),
    BlockStat('block_byte_write_leaf_delta_lt40', 'number of leaf page deltas written that were between 20-40 percent the size of the full image'),
    BlockStat('block_byte_write_leaf_delta_lt60', 'number of leaf page deltas written that were between 40-60 percent the size of the full image'),
    BlockStat('block_byte_write_leaf_delta_lt80', 'number of leaf page deltas written that were between 60-80 percent the size of the full image'),
    BlockStat('block_byte_write_leaf_disk', 'bytes written for leaf pages after compression and encryption', 'size'),
    BlockStat('block_byte_write_mmap', 'bytes written via memory map API', 'size'),
    BlockStat('block_byte_write_saved_delta_intl', 'bytes saved from being written when using internal page deltas', 'size'),
    BlockStat('block_byte_write_saved_delta_leaf', 'bytes saved from being written when using leaf page deltas', 'size'),
    BlockStat('block_byte_write_syscall', 'bytes written via system call API', 'size'),
    BlockStat('block_first_srch_buckets', 'first-fit allocation size buckets scanned'),
    BlockStat('block_first_srch_searches', 'first-fit allocation searches'),
    BlockStat('block_first_srch_walk_time', 'time spent(usecs) on the most recent search of available extents during first-fit allocation', 'no_clear,no_scale'),
    BlockStat('block_map_read', 'mapped blocks read'),
    BlockStat('block_preload', 'blocks pre-loaded'),
    BlockStat('block_read', 'blocks read'),
    BlockStat('block_remap_file_resize', 'number of times the file was remapped because it changed size via fallocate or truncate'),
    BlockStat('block_remap_file_write', 'number of times the region was remapped via write'),
    BlockStat('block_write', 'blocks written'),

    ##########################################
    # Cache statistics
    ##########################################
    CacheStat('cache_bytes_dirty_ingest', 'tracked dirty bytes in the cache from the ingest btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_dirty_internal_ingest', 'tracked dirty internal page bytes in the cache from the ingest btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_dirty_internal_stable', 'tracked dirty internal page bytes in the cache from the stable btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_dirty_leaf_ingest', 'tracked dirty leaf page bytes in the cache from the ingest btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_dirty_leaf_stable', 'tracked dirty leaf page bytes in the cache from the stable btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_dirty_stable', 'tracked dirty bytes in the cache from the stable btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_hs', 'bytes belonging to the history store table in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_hs_dirty', 'dirty bytes belonging to the history store table in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_hs_updates', 'update bytes belonging to the history store table in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_image', 'bytes belonging to page images in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_image_ingest', 'bytes belonging to page images in the cache from the ingest btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_image_stable', 'bytes belonging to page images in the cache from the stable btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_internal', 'tracked bytes belonging to internal pages in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_internal_ingest', 'tracked bytes belonging to internal pages in the cache from the ingest btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_internal_stable', 'tracked bytes belonging to internal pages in the cache from the stable btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_leaf', 'tracked bytes belonging to leaf pages in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_leaf_ingest', 'tracked bytes belonging to leaf pages in the cache from the ingest btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_leaf_stable', 'tracked bytes belonging to leaf pages in the cache from the stable btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_max', 'maximum bytes configured', 'no_clear,no_scale,size', otel_type='otel_gauge'),
    CacheStat('cache_bytes_other', 'bytes not belonging to page images in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_updates', 'bytes allocated for updates', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_updates_ingest', 'bytes allocated for updates from the ingest btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_updates_stable', 'bytes allocated for updates from the stable btrees', 'no_clear,no_scale,size'),
    CacheStat('cache_hazard_checks', 'hazard pointer check calls'),
    CacheStat('cache_hazard_max', 'hazard pointer maximum array length', 'max_aggregate,no_scale'),
    CacheStat('cache_hazard_walks', 'hazard pointer check entries walked'),
    CacheStat('cache_hs_ondisk', 'history store table on-disk size', 'no_clear,no_scale,size'),
    CacheStat('cache_hs_ondisk_max', 'history store table max on-disk size', 'no_clear,no_scale,size'),
    CacheStat('cache_overhead', 'percentage overhead', 'no_clear,no_scale'),
    CacheStat('cache_pages_dirty', 'tracked dirty pages in the cache', 'no_clear,no_scale'),
    CacheStat('cache_pages_dirty_ingest', 'tracked dirty pages in the cache from the ingest btrees', 'no_clear,no_scale'),
    CacheStat('cache_pages_dirty_stable', 'tracked dirty pages in the cache from the stable btrees', 'no_clear,no_scale'),
    CacheStat('cache_pages_inuse', 'pages currently held in the cache', 'no_clear,no_scale', 'otel_gauge'),
    CacheStat('cache_pages_inuse_ingest', 'pages currently held in the cache from the ingest btrees', 'no_clear,no_scale'),
    CacheStat('cache_pages_inuse_leaf', 'leaf pages currently held in the cache', 'no_clear,no_scale'),
    CacheStat('cache_pages_inuse_stable', 'pages currently held in the cache from the stable btrees', 'no_clear,no_scale'),
    CacheStat('cache_read_app_count', 'application threads page read from disk to cache count'),
    CacheStat('cache_read_app_time', 'application threads page read from disk to cache time (usecs)'),
    CacheStat('cache_scrub_image_bytes', 'bytes of clean re-instantiation images retained by checkpoint scrub', 'no_clear,no_scale,size'),
    CacheStat('cache_scrub_image_pages', 'pages with a clean re-instantiation image retained by checkpoint scrub', 'no_clear,no_scale'),
    CacheStat('cache_shared_dsk_bytes_duplicate', 'shared disk bytes saved by sharing duplicate disk images', 'no_clear,no_scale,size'),
    CacheStat('cache_shared_dsk_hash_size', 'shared disk hash table size', 'no_clear,no_scale'),
    CacheStat('cache_shared_dsk_hit', 'shared disk hit'),
    CacheStat('cache_shared_dsk_lock_contention', 'shared disk bucket lock contention count'),
    CacheStat('cache_shared_dsk_miss', 'shared disk miss'),
    CacheStat('cache_tolerance_level', 'cache tolerance configured', 'no_clear,no_scale,size'),
    CacheStat('cache_top5_dirty_pct', 'percentage of cache held as dirty leaf bytes by the top 5 tables', 'no_clear,no_scale'),
    CacheStat('cache_top5_inuse_pct', 'percentage of cache held by the top 5 tables', 'no_clear,no_scale'),
    CacheStat('cache_top5_updates_pct', 'percentage of cache held as update bytes by the top 5 tables', 'no_clear,no_scale'),
    CacheStat('cache_top_dirty_pct', 'percentage of cache held as dirty leaf bytes by the top 32 tables', 'no_clear,no_scale'),
    CacheStat('cache_top_inuse_pct', 'percentage of cache held by the top 32 tables', 'no_clear,no_scale'),
    CacheStat('cache_top_updates_pct', 'percentage of cache held as update bytes by the top 32 tables', 'no_clear,no_scale'),
    CacheStat('cache_trees_16mb_256mb', 'trees with at least 16MB and less than 256MB of leaf pages in the cache, as of the last sweep', 'no_clear,no_scale'),
    CacheStat('cache_trees_1mb_16mb', 'trees with at least 1MB and less than 16MB of leaf pages in the cache, as of the last sweep', 'no_clear,no_scale'),
    CacheStat('cache_trees_dirty_leaf', 'trees with dirty leaf pages in the cache, as of the last sweep', 'no_clear,no_scale'),
    CacheStat('cache_trees_ge_256mb', 'trees with at least 256MB of leaf pages in the cache, as of the last sweep', 'no_clear,no_scale'),
    CacheStat('cache_trees_lt_1mb', 'trees with less than 1MB of leaf pages in the cache, as of the last sweep', 'no_clear,no_scale'),
    CacheStat('cache_trees_no_leaf', 'trees with no leaf pages in the cache, as of the last sweep', 'no_clear,no_scale'),
    CacheStat('cache_truncate_txn_uncommitted_bytes', 'pages dirtied by fast-truncate in uncommitted txn - bytes', 'no_clear,no_scale,size'),
    CacheStat('cache_updates_txn_uncommitted_bytes', 'updates in uncommitted txn - bytes', 'no_clear,no_scale,size'),
    CacheStat('cache_updates_txn_uncommitted_count', 'updates in uncommitted txn - count', 'no_clear,no_scale,size'),
    CacheStat('cache_write_app_count', 'application threads page write from cache to disk count'),
    CacheStat('cache_write_app_time', 'application threads page write from cache to disk time (usecs)'),
    CacheStat('npos_evict_walk_max', 'eviction walk restored - had to walk this many pages', 'max_aggregate,no_scale'),
    CacheStat('npos_read_walk_max', 'npos read - had to walk this many pages', 'max_aggregate,no_scale'),

    ##########################################
    # Eviction statistics
    ##########################################
    EvictStat('eviction_active_workers', 'eviction worker thread active', 'no_clear', otel_type='otel_gauge'),
    EvictStat('eviction_aggressive_set', 'eviction currently operating in aggressive mode', 'no_clear,no_scale'),
    EvictStat('eviction_app_attempt', 'page evict attempts by application threads', otel_type='otel_counter'),
    EvictStat('eviction_app_bounded_wait_exceeded', 'application eviction assists stopped when the bounded wait was exhausted'),
    EvictStat('eviction_app_dirty_attempt', 'modified page evict attempts by application threads'),
    EvictStat('eviction_app_dirty_fail', 'modified page evict failures by application threads'),
    EvictStat('eviction_app_fail', 'page evict failures by application threads', otel_type='otel_counter'),
    EvictStat('eviction_app_time', 'application thread time evicting (usecs)'),
    EvictStat('eviction_ckpt_snapshot_declined', 'evictions that found no snapshot published by the running checkpoint'),
    EvictStat('eviction_clear_ordinary', 'pages removed from the ordinary queue to be queued for urgent eviction'),
    EvictStat('eviction_consider_prefetch', 'pages considered for eviction that were brought in by pre-fetch', 'no_clear,no_scale'),
    EvictStat('eviction_dhandle_complete_walk', 'eviction server completed walks of all dhandles', 'no_clear,no_scale'),
    EvictStat('eviction_disagg_publish_cleared', 'disaggregated tables the eviction server published'),
    EvictStat('eviction_empty_score', 'eviction empty score', 'no_clear,no_scale', otel_type='otel_gauge'),
    EvictStat('eviction_fail', 'pages selected for eviction unable to be evicted'),
    EvictStat('eviction_fail_active_children_on_an_internal_page', 'pages selected for eviction unable to be evicted because of active children on an internal page'),
    EvictStat('eviction_fail_checkpoint_no_ts', 'pages selected for eviction unable to be evicted because of race between checkpoint and updates without timestamps'),
    EvictStat('eviction_fail_in_reconciliation', 'pages selected for eviction unable to be evicted because of failure in reconciliation'),
    EvictStat('eviction_fail_ingest', 'pages selected for eviction unable to be evicted belonging to ingest btrees'),
    EvictStat('eviction_force', 'forced eviction - pages selected count'),
    EvictStat('eviction_force_clean', 'forced eviction - pages evicted that were clean count'),
    EvictStat('eviction_force_delete', 'forced eviction - pages selected because of too many deleted items count'),
    EvictStat('eviction_force_dirty', 'forced eviction - pages evicted that were dirty count'),
    EvictStat('eviction_force_fail', 'forced eviction - pages selected unable to be evicted count'),
    EvictStat('eviction_force_hs', 'forced eviction - history store pages selected while session has history store cursor open'),
    EvictStat('eviction_force_hs_fail', 'forced eviction - history store pages failed to evict while session has history store cursor open'),
    EvictStat('eviction_force_hs_success', 'forced eviction - history store pages successfully evicted while session has history store cursor open'),
    EvictStat('eviction_force_ingest_fail', 'forced eviction - pages selected belonging to ingest btrees unable to be evicted count'),
    EvictStat('eviction_force_ingest_success', 'forced eviction - pages evicted belonging to ingest btrees count'),
    EvictStat('eviction_force_long_update_list', 'forced eviction - pages selected because of a large number of updates to a single item'),
    EvictStat('eviction_force_no_retry', 'forced eviction - do not retry count to evict pages selected to evict during reconciliation'),
    EvictStat('eviction_get_ref_empty', 'eviction calls to get a page found queue empty', otel_type='otel_counter'),
    EvictStat('eviction_get_ref_empty2', 'eviction calls to get a page found queue empty after locking'),
    EvictStat('eviction_ingest_success', 'ingest pages evicted'),
    EvictStat('eviction_internal_pages_already_queued', 'internal pages seen by eviction walk that are already queued'),
    EvictStat('eviction_internal_pages_queued', 'internal pages queued for eviction'),
    EvictStat('eviction_internal_pages_seen', 'internal pages seen by eviction walk'),
    EvictStat('eviction_interrupted_by_app', 'application requested eviction interrupt'),
    EvictStat('eviction_maximum_attempts_to_evict_page', 'maximum number of times a page tried to be evicted', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_attempts_to_queue_page', 'maximum number of times a page tried to be added to eviction queue but fail', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_clean_page_size_per_checkpoint', 'maximum clean page size seen at eviction per checkpoint', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_dirty_page_size_per_checkpoint', 'maximum dirty page size seen at eviction per checkpoint', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_milliseconds', 'maximum milliseconds spent at a single eviction', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_milliseconds_per_checkpoint', 'maximum milliseconds spent at a single eviction per checkpoint', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_unvisited_gen_gap', 'maximum gap between unvisited page and connection evict pass generation seen at eviction', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_unvisited_gen_gap_per_checkpoint', 'maximum gap between unvisited page and connection evict pass generation seen at eviction per checkpoint', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_updates_page_size_per_checkpoint', 'maximum updates page size seen at eviction per checkpoint', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_visited_gen_gap', 'maximum gap between visited page and connection evict pass generation seen at eviction', 'no_clear,no_scale,size'),
    EvictStat('eviction_maximum_visited_gen_gap_per_checkpoint', 'maximum gap between visited page and connection evict pass generation seen at eviction per checkpoint', 'no_clear,no_scale,size'),
    EvictStat('eviction_page_locked_interrupted', 'application requested page acquisition interruption'),
    EvictStat('eviction_pages_already_queued', 'pages seen by eviction walk that are already queued'),
    EvictStat('eviction_pages_in_parallel_with_checkpoint', 'pages evicted in parallel with checkpoint'),
    EvictStat('eviction_pages_ordinary_queued', 'pages queued for eviction'),
    EvictStat('eviction_pages_queued_oldest', 'pages queued for urgent eviction during walk'),
    EvictStat('eviction_pages_queued_post_lru', 'pages queued for eviction post lru sorting'),
    EvictStat('eviction_pages_queued_urgent', 'pages queued for urgent eviction'),
    EvictStat('eviction_pages_queued_urgent_hs_dirty', 'pages queued for urgent eviction from history store due to high dirty content'),
    EvictStat('eviction_pages_remaining_in_queue', 'pages already in queue when topping up'),
    EvictStat('eviction_queue_empty', 'eviction server candidate queue empty when topping up'),
    EvictStat('eviction_queue_not_empty', 'eviction server candidate queue not empty when topping up'),
    EvictStat('eviction_reentry_hs_eviction_milliseconds', 'total milliseconds spent inside reentrant history store evictions in a reconciliation', 'no_clear,no_scale,size'),
    EvictStat('eviction_refill_waiters', 'threads waiting for candidates, summed over eviction server refills'),
    EvictStat('eviction_restored_pos', 'eviction walk restored position'),
    EvictStat('eviction_restored_pos_differ', 'eviction walk restored position differs from the saved one'),
    EvictStat('eviction_root_pages_skipped', 'eviction server skipped the root pages'),
    EvictStat('eviction_server_evict_attempt', 'evict page attempts by eviction server'),
    EvictStat('eviction_server_evict_fail', 'evict page failures by eviction server'),
    EvictStat('eviction_server_oldest_id_time', 'eviction server time updating the pinned timestamp and oldest transaction ID (usecs)'),
    EvictStat('eviction_server_pages_queued_ahead_of_checkpoint', 'eviction server queued pages with updates above the checkpoint timestamp for the running checkpoint to adopt'),
    EvictStat('eviction_server_pass_time', 'eviction server time in eviction passes, including backoff waits and server-driven eviction (usecs)'),
    EvictStat('eviction_server_push_pages_failed_when_flaging', 'eviction server push pages to queue failed because of racing with setting flag'),
    # Note eviction_server_evict_attempt - eviction_server_evict_fail = evict page successes by eviction server.
    EvictStat('eviction_server_refill_end_filled', 'eviction server refills that ended with the queue filled'),
    EvictStat('eviction_server_refill_end_interrupted', 'eviction server refills that ended because a handle operation interrupted the walk'),
    EvictStat('eviction_server_refill_end_lap_complete', 'eviction server refills that ended after visiting every handle'),
    EvictStat('eviction_server_refill_end_shutdown', 'eviction server refills that ended for shutdown or cache pool reconfiguration'),
    EvictStat('eviction_server_refill_handle_lock_time', 'eviction server time waiting for the handle list lock during queue refills (usecs)'),
    EvictStat('eviction_server_refill_time', 'eviction server time refilling eviction queues (usecs)'),
    EvictStat('eviction_server_refill_tree_walk_time', 'eviction server time walking trees during queue refills (usecs)'),
    EvictStat('eviction_server_skip_checkpointing_trees', 'eviction server skips trees that are being checkpointed'),
    EvictStat('eviction_server_skip_dirty_pages_during_checkpoint', 'eviction server skips dirty pages during a running checkpoint'),
    EvictStat('eviction_server_skip_disagg_trees_checkpointed', 'eviction server skips disaggregated trees already visited by the ongoing checkpoint'),
    EvictStat('eviction_server_skip_history_store_pages_with_updates_during_checkpoint', 'eviction server skips clean history store pages with updates when a precise checkpoint is in progress'),
    EvictStat('eviction_server_skip_ingest_trees', 'eviction server skips ingest btrees in disagg'),
    EvictStat('eviction_server_skip_intl_page_non_aggressive', 'eviction server skipped the internal pages if eviction is not in aggressive mode'),
    EvictStat('eviction_server_skip_intl_page_with_active_child', 'eviction server skips internal pages as it has an active child'),
    EvictStat('eviction_server_skip_metatdata_with_history', 'eviction server skips metadata pages with history'),
    EvictStat('eviction_server_skip_pages_already_in_urgent_queue', 'eviction server skipped the pages already in the urgent queue'),
    EvictStat('eviction_server_skip_pages_checkpoint_timestamp', 'eviction server skips pages that are written with transactions greater than the checkpoint timestamp'),
    EvictStat('eviction_server_skip_pages_last_running', 'eviction server skips pages that are written with transactions greater than the last running'),
    EvictStat('eviction_server_skip_pages_prune_timestamp', 'eviction server skips pages that are written with transactions greater than the prune timestamp'),
    EvictStat('eviction_server_skip_pages_prune_timestamp_not_move', 'eviction server skips pages that have been reconciled previously at the same prune timestamp'),
    EvictStat('eviction_server_skip_pages_restored_unchanged', 'eviction server skips restored pages whose pinned stable timestamp and oldest transaction ID have not moved since the last eviction'),
    EvictStat('eviction_server_skip_pages_retry', 'eviction server skips pages that previously failed eviction and likely will again'),
    EvictStat('eviction_server_skip_stable_trees', 'eviction server skips stable btrees in disagg'),
    EvictStat('eviction_server_skip_stale_disagg_pages', 'eviction server skips pages on an outdated disaggregated read-only btree that a reader still has open'),
    EvictStat('eviction_server_skip_trees_eviction_disabled', 'eviction server skips trees that disable eviction'),
    EvictStat('eviction_server_skip_trees_not_useful_before', 'eviction server skips trees that were not useful before'),
    EvictStat('eviction_server_skip_trees_read_only', 'eviction server skips btrees that are read-only when looking only for dirty or update pages and the btree holds none'),
    EvictStat('eviction_server_skip_trees_stick_in_cache', 'eviction server skips trees that are configured to stick in cache'),
    EvictStat('eviction_server_skip_trees_too_many_active_walks', 'eviction server skips trees because there are too many active walks'),
    EvictStat('eviction_server_skip_trees_walk_complete', 'eviction server skips resuming trees whose walk already traversed the whole tree'),
    EvictStat('eviction_server_skip_unwanted_pages', 'eviction server skips pages that we do not want to evict'),
    EvictStat('eviction_server_skip_unwanted_tree', 'eviction server skips tree that we do not want to evict'),
    EvictStat('eviction_server_skip_unwanted_tree_early', 'eviction server skips tree that we do not want to evict before releasing the handle list lock'),
    EvictStat('eviction_server_slept', 'eviction server slept, because we did not make progress with eviction'),
    EvictStat('eviction_server_slept_time', 'eviction server time sleeping because eviction made no progress (usecs)'),
    EvictStat('eviction_server_walk_dominating_cache', 'eviction server walks trees within their walk period because they dominate the cache'),
    EvictStat('eviction_server_walk_dominating_cache_unproductive', 'eviction server walks trees within their walk period because they dominate the cache but queues no pages'),
    EvictStat('eviction_server_walk_one_page_target_unproductive', 'eviction server walks trees that queue no pages for a one-page target'),
    EvictStat('eviction_slow', 'eviction server unable to reach eviction goal'),
    EvictStat('eviction_stable_state_workers', 'eviction worker thread stable number', 'no_clear', otel_type='otel_gauge'),
    EvictStat('eviction_state', 'eviction state', 'no_clear,no_scale'),
    EvictStat('eviction_target_strategy_clean', 'eviction walk target strategy clean pages'),
    EvictStat('eviction_target_strategy_dirty', 'eviction walk target strategy dirty pages'),
    EvictStat('eviction_target_strategy_updates', 'eviction walk target strategy pages with updates'),
    EvictStat('eviction_threshold_cache_full_target', 'eviction threshold cache full target multiplied by 100 for precision'),
    EvictStat('eviction_threshold_cache_full_trigger', 'eviction threshold cache full trigger multiplied by 100 for precision'),
    EvictStat('eviction_threshold_dirty_target', 'eviction threshold dirty target multiplied by 100 for precision'),
    EvictStat('eviction_threshold_dirty_trigger', 'eviction threshold dirty trigger multiplied by 100 for precision'),
    EvictStat('eviction_threshold_updates_target', 'eviction threshold updates target multiplied by 100 for precision'),
    EvictStat('eviction_threshold_updates_trigger', 'eviction threshold updates trigger multiplied by 100 for precision'),
    EvictStat('eviction_timed_out_ops', 'operations timed out waiting for space in cache'),
    EvictStat('eviction_walk', 'pages walked for eviction'),
    EvictStat('eviction_walk_from_root', 'eviction walks started from root of tree'),
    EvictStat('eviction_walk_leaf_notfound', 'eviction server waiting for a leaf page'),
    EvictStat('eviction_walk_passes', 'eviction passes of a file'),
    EvictStat('eviction_walk_random_returns_null_position', 'eviction walks random search fails to locate a page, results in a null position'),
    EvictStat('eviction_walk_restart', 'eviction walks restarted'),
    EvictStat('eviction_walk_saved_pos', 'eviction walks started from saved location in tree'),
    EvictStat('eviction_walk_sleeps', 'eviction walk most recent sleeps for checkpoint handle gathering'),
    EvictStat('eviction_walks_abandoned', 'eviction walks abandoned'),
    EvictStat('eviction_walks_active', 'files with active eviction walks', 'no_clear,no_scale'),
    EvictStat('eviction_walks_ended', 'eviction walks reached end of tree'),
    EvictStat('eviction_walks_gave_up_no_targets', 'eviction walks gave up because they saw too many pages and found no candidates'),
    EvictStat('eviction_walks_gave_up_ratio', 'eviction walks gave up because they saw too many pages and found too few candidates'),
    EvictStat('eviction_walks_started', 'files with new eviction walks started'),
    EvictStat('eviction_walks_stopped', 'eviction walks gave up because they restarted their walk twice'),
    EvictStat('eviction_worker_evict_attempt', 'evict page attempts by eviction worker threads', otel_type='otel_counter'),
    EvictStat('eviction_worker_evict_fail', 'evict page failures by eviction worker threads', otel_type='otel_counter'),
    EvictStat('eviction_worker_lock_wait_time', 'time eviction worker threads spend waiting for locks (usecs)'),
    # Note eviction_worker_evict_attempt - eviction_worker_evict_fail = evict page successes by eviction worker threads.

    ##########################################
    # Capacity statistics
    ##########################################
    CapacityStat('capacity_bytes_ckpt', 'bytes written for checkpoint'),
    CapacityStat('capacity_bytes_evict', 'bytes written for eviction'),
    CapacityStat('capacity_bytes_log', 'bytes written for log'),
    CapacityStat('capacity_bytes_read', 'bytes read'),
    CapacityStat('capacity_bytes_written', 'bytes written total'),
    CapacityStat('capacity_threshold', 'threshold to call fsync'),
    CapacityStat('capacity_time_ckpt', 'time waiting during checkpoint (usecs)'),
    CapacityStat('capacity_time_evict', 'time waiting during eviction (usecs)'),
    CapacityStat('capacity_time_log', 'time waiting during logging (usecs)'),
    CapacityStat('capacity_time_read', 'time waiting during read (usecs)'),
    CapacityStat('capacity_time_total', 'time waiting due to total capacity (usecs)'),
    CapacityStat('fsync_all_fh', 'background fsync file handles synced'),
    CapacityStat('fsync_all_fh_total', 'background fsync file handles considered'),
    CapacityStat('fsync_all_time', 'background fsync time (msecs)', 'no_clear,no_scale'),

    ##########################################
    # Checkpoint Cleanup statistics
    ##########################################
    CheckpointCleanupStat('checkpoint_cleanup_duration', 'most recent duration on all eligible files (usecs)', 'no_clear,no_scale'),
    CheckpointCleanupStat('checkpoint_cleanup_handle_processed', 'most recent handles processed'),
    CheckpointCleanupStat('checkpoint_cleanup_inmem_pages_visited', 'most recent in-memory pages visited'),
    CheckpointCleanupStat('checkpoint_cleanup_success', 'successful calls'),
    CheckpointCleanupStat('checkpoint_cleanup_thread_start', 'checkpoint cleanup thread started'),
    CheckpointCleanupStat('checkpoint_cleanup_thread_stop', 'checkpoint cleanup thread stopped'),

    ##########################################
    # Checkpoint statistics
    ##########################################
    CheckpointStat('checkpoint_disagg_metadata_apply', 'metadata operations applied during disaggregated checkpoint', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_disagg_metadata_drain_time', 'shared metadata queue drain most recent time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_disagg_metadata_unstable', 'metadata operations skipped during disaggregated checkpoint because they were not stable', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_fsync_post', 'fsync calls after allocating the transaction ID'),
    CheckpointStat('checkpoint_fsync_post_duration', 'fsync duration after allocating the transaction ID (usecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_generation', 'generation', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_handle_applied', 'most recent handles applied'),
    CheckpointStat('checkpoint_handle_apply_duration', 'most recent duration for gathering applied handles (usecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_handle_drop_duration', 'most recent duration for checkpoint dropping all handles (usecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_handle_dropped', 'most recent handles checkpoint dropped'),
    CheckpointStat('checkpoint_handle_duration', 'most recent duration for gathering all handles (usecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_handle_lock_duration', 'most recent duration for locking the handles (usecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_handle_locked', 'most recent handles metadata locked'),
    CheckpointStat('checkpoint_handle_skip_duration', 'most recent duration for gathering skipped handles (usecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_handle_skipped', 'most recent handles skipped'),
    CheckpointStat('checkpoint_handle_walked', 'most recent handles walked'),
    CheckpointStat('checkpoint_hs_pages_reconciled', 'number of history store pages reconciled'),
    CheckpointStat('checkpoint_hs_pages_skipped_new_dirty', 'number of history store pages skipped because they were first dirtied after the history store pass started'),
    CheckpointStat('checkpoint_pages_reconciled', 'number of pages reconciled'),
    CheckpointStat('checkpoint_pages_reconciled_bytes', 'number of bytes reconciled'),
    CheckpointStat('checkpoint_pages_reconciliation_skipped_evict_snapshot', 'number of pages whose reconciliation was skipped because eviction already reconciled them under the checkpoint snapshot'),
    CheckpointStat('checkpoint_pages_visited_internal', 'number of internal pages visited'),
    CheckpointStat('checkpoint_pages_visited_leaf', 'number of leaf pages visited'),
    CheckpointStat('checkpoint_parallel_pages_reconciled', 'number of pages reconciled by checkpoint parallel worker threads'),
    CheckpointStat('checkpoint_parallel_wait_time', 'time the checkpoint thread spent waiting for parallel reconciliation workers (usecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_prep_max', 'prepare max time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_prep_min', 'prepare min time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_prep_recent', 'prepare most recent time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_prep_running', 'prepare currently running', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_prep_total', 'prepare total time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_presync', 'number of handles visited after writes complete'),
    CheckpointStat('checkpoint_rec_stable_write', 'total time (msecs) writing pages to stable storage during checkpoint reconciliation'),
    CheckpointStat('checkpoint_scrub_max', 'scrub max time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_scrub_min', 'scrub min time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_scrub_recent', 'scrub most recent time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_scrub_target', 'scrub dirty target', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_scrub_total', 'scrub total time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_skipped', 'checkpoints skipped because database was clean'),
    CheckpointStat('checkpoint_state', 'progress state', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_stepdown_time_max', 'step down checkpoint max time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_stepdown_time_min', 'step down checkpoint min time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_stepdown_time_recent', 'step down checkpoint most recent time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_stepdown_time_total', 'step down checkpoint total time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_stop_stress_active', 'stop timing stress active', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_sync', 'number of files synced'),
    CheckpointStat('checkpoint_sync_rec_pct', 'the percentage of checkpoint sync time spent in reconciliation across all threads', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_time_max', 'max time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_time_min', 'min time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_time_recent', 'most recent time (msecs)', 'no_clear,no_scale', otel_type='otel_gauge'),
    CheckpointStat('checkpoint_time_total', 'total time (msecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoint_tree_duration', 'time spent on per-tree checkpoint work (usecs)'),
    CheckpointStat('checkpoint_wait_reduce_dirty', 'wait cycles while cache dirty level is decreasing'),
    CheckpointStat('checkpoint_walk_time', 'time the checkpoint thread spent walking trees during checkpoint (usecs)', 'no_clear,no_scale'),
    CheckpointStat('checkpoints_api', 'number of checkpoints started by api'),
    CheckpointStat('checkpoints_compact', 'number of checkpoints started by compaction'),
    CheckpointStat('checkpoints_total_failed', 'total failed number of checkpoints'),
    CheckpointStat('checkpoints_total_succeed', 'total succeed number of checkpoints'),

    ##########################################
    # Cursor operations
    ##########################################
    CursorStat('cursor_bulk_count', 'bulk cursor count', 'no_clear,no_scale'),
    CursorStat('cursor_cache', 'cursor close calls that result in cache'),
    CursorStat('cursor_cached_count', 'cached cursor count', 'no_clear,no_scale'),
    CursorStat('cursor_create', 'cursor create calls'),
    CursorStat('cursor_insert', 'insert calls', '', 'otel_counter'),
    CursorStat('cursor_insert_bulk', 'cursor bulk loaded cursor insert calls'),
    CursorStat('cursor_insert_bytes', 'cursor insert key and value bytes', 'size'),
    CursorStat('cursor_modify', 'cursor modify calls'),
    CursorStat('cursor_modify_bytes', 'cursor modify key and value bytes affected', 'size'),
    CursorStat('cursor_modify_bytes_touch', 'cursor modify value bytes modified', 'size'),
    CursorStat('cursor_next', 'cursor next calls'),
    CursorStat('cursor_next_raw_kv_batch', 'cursor next raw key value batch calls'),
    CursorStat('cursor_next_raw_kv_batch_allocations', 'number of memory allocations performed in service of cursor next raw key value batch'),
    CursorStat('cursor_next_raw_kv_batch_requested', 'number of results requested by callers of cursor next raw key value batch'),
    CursorStat('cursor_next_raw_kv_batch_result', 'number of results returned by cursor next raw key value batch'),
    CursorStat('cursor_prev', 'cursor prev calls'),
    CursorStat('cursor_remove', 'cursor remove calls'),
    CursorStat('cursor_remove_bytes', 'cursor remove key bytes removed', 'size'),
    CursorStat('cursor_reopen', 'cursors reused from cache'),
    CursorStat('cursor_reserve', 'cursor reserve calls'),
    CursorStat('cursor_reset', 'cursor reset calls'),
    CursorStat('cursor_restart', 'cursor operation restarted'),
    CursorStat('cursor_search', 'cursor search calls'),
    CursorStat('cursor_search_hs', 'cursor search history store calls'),
    CursorStat('cursor_search_near', 'cursor search near calls'),
    CursorStat('cursor_truncate', 'cursor truncate calls'),
    CursorStat('cursor_truncate_keys_deleted', 'cursor truncates performed on individual keys'),
    CursorStat('cursor_update', 'cursor update calls'),
    CursorStat('cursor_update_bytes', 'cursor update key and value bytes', 'size'),
    CursorStat('cursor_update_bytes_changed', 'cursor update value size change', 'size'),
    CursorStat('cursor_write_exceeds_disagg_page_limit', 'cursor writes rejected for exceeding the maximum disaggregated page size'),

    ##########################################
    # Cursor sweep
    ##########################################
    CursorSweepStat('cursor_sweep', 'cursor sweeps'),
    CursorSweepStat('cursor_sweep_buckets', 'cursor sweep buckets'),
    CursorSweepStat('cursor_sweep_closed', 'cursor sweep cursors closed'),
    CursorSweepStat('cursor_sweep_examined', 'cursor sweep cursors examined'),

    ##########################################
    # Disagg statistics
    ##########################################
    DisaggStat('disagg_abandon_checkpoint_failed', 'abandon checkpoints failed'),
    DisaggStat('disagg_abandon_checkpoint_succeed', 'abandon checkpoints succeeded'),
    DisaggStat('disagg_apply_checkpoint_meta_time', 'apply checkpoint metadata most recent time (msecs)'),
    DisaggStat('disagg_checkpoint_binary_compatible_version',
        'checkpoint metadata compatible version this binary supports', 'no_clear,no_scale'),
    DisaggStat('disagg_checkpoint_binary_version',
        'checkpoint metadata version this binary writes', 'no_clear,no_scale'),
    DisaggStat('disagg_checkpoint_defer', 'checkpoint pick-ups deferred for active transaction snapshots'),
    DisaggStat('disagg_checkpoint_defer_adopt_wait',
        'time the most recently adopted checkpoint spent deferred, zero if adopted on delivery (msecs)', 'no_clear,no_scale'),
    DisaggStat('disagg_checkpoint_delivered_lsn', 'most recently delivered checkpoint metadata LSN', 'no_clear,no_scale'),
    DisaggStat('disagg_checkpoint_meta_lsn', 'most recently adopted checkpoint metadata LSN', 'no_clear,no_scale'),
    DisaggStat('disagg_checkpoint_storage_compatible_version',
        'checkpoint metadata compatible version of the most recently picked up checkpoint: 0 none',
        'no_clear,no_scale'),
    DisaggStat('disagg_checkpoint_storage_version',
        'checkpoint metadata version of the most recently picked up checkpoint: 0 none',
        'no_clear,no_scale'),
    DisaggStat('disagg_conn_reconfig', 'connection reconfiguration'),
    DisaggStat('disagg_database_size', 'database size', 'size'),
    DisaggStat('disagg_drop_refused_unpublished_data', 'drops refused because the table holds unpublished data'),
    DisaggStat('disagg_ingest_create_on_open', 'ingest tables created on first open'),
    DisaggStat('disagg_ingest_create_on_open_time', 'time spent creating ingest tables on first open (usecs)'),
    DisaggStat('disagg_ingest_stable_tombstone_stripped', 'ingest-to-stable tombstone escape bytes stripped'),
    DisaggStat('disagg_pick_up_checkpoint_time', 'pick up checkpoint most recent time (msecs)'),
    DisaggStat('disagg_pick_up_checkpoint_time_startup', 'pick up checkpoint time at startup (msecs)'),
    DisaggStat('disagg_pick_up_file_meta_inserted', 'new file metadata entries inserted during checkpoint pick-up'),
    DisaggStat('disagg_pick_up_file_meta_updated', 'existing file metadata entries updated during checkpoint pick-up'),
    DisaggStat('disagg_role_leader', 'role leader'),
    DisaggStat('disagg_schema_awaiting_checkpoint', 'schema operations currently awaiting a checkpoint', 'no_clear,no_scale', 'otel_gauge'),
    DisaggStat('disagg_schema_awaiting_checkpoint_oldest', 'oldest schema operation currently awaiting a checkpoint, age since publish (secs)', 'no_clear,no_scale', 'otel_gauge'),
    DisaggStat('disagg_schema_awaiting_publish', 'schema operations currently awaiting publish', 'no_clear,no_scale', 'otel_gauge'),
    DisaggStat('disagg_schema_awaiting_publish_oldest', 'oldest schema operation currently awaiting publish, age (secs)', 'no_clear,no_scale', 'otel_gauge'),
    DisaggStat('disagg_schema_canceled', 'unpublished schema operations canceled by a drop'),
    DisaggStat('disagg_snapshot_rebuild', 'snapshots rebuilt after racing a checkpoint pick-up or role change'),
    # FIXME-WT-18206: remove the mode statistic along with the legacy escaped-stable support.
    DisaggStat('disagg_stable_tombstone_encoding',
        'stable tombstone encoding mode: 0 not yet determined, 1 legacy escaped, 2 unescaped',
        'no_clear,no_scale'),
    DisaggStat('disagg_step_down_attempted', 'step downs attempted'),
    DisaggStat('disagg_step_down_completed', 'step downs completed'),
    DisaggStat('disagg_step_down_in_progress', 'step down in progress', 'no_clear,no_scale'),
    DisaggStat('disagg_step_down_time', 'step down most recent time (msecs)'),
    DisaggStat('disagg_step_down_window_creates', 'tables created without a stable constituent while the step-down timestamp is set'),
    DisaggStat('disagg_step_up_checkpoint_restart_time', 'step up checkpoint restart most recent time (msecs)'),
    DisaggStat('disagg_step_up_clear_ingest_retry', 'step up ingest table clear truncates retried after a conflict'),
    DisaggStat('disagg_step_up_deferred_pickup_retries', 'step up deferred checkpoint pickup retries before stepping up'),
    DisaggStat('disagg_step_up_deferred_pickup_retry_time', 'step up deferred checkpoint pickup retry most recent time (msecs)'),
    DisaggStat('disagg_step_up_in_progress', 'step up in progress', 'no_clear,no_scale'),
    DisaggStat('disagg_step_up_ingest_drain_bytes', 'step up ingest table drain bytes moved to stable tables'),
    DisaggStat('disagg_step_up_ingest_drain_orphan_remove', 'step up ingest table drain keys with orphan removes skipped', otel_type='otel_counter'),
    DisaggStat('disagg_step_up_ingest_drain_time', 'step up ingest table drain most recent time (msecs)'),
    DisaggStat('disagg_step_up_ingest_tables_drained', 'step up ingest tables drained'),
    DisaggStat('disagg_step_up_missing_stable_create_time', 'step up missing stable table create most recent time (msecs)'),
    DisaggStat('disagg_step_up_missing_stable_tables_created', 'step up missing stable tables created'),
    DisaggStat('disagg_step_up_time', 'step up most recent time (msecs)'),
    DisaggStat('disagg_victim_cache_app_thread_put_time', 'time application threads spent adding pages to the victim cache (usecs)'),
    DisaggStat('disagg_victim_cache_app_thread_puts', 'pages added to the victim cache by application threads'),
    DisaggStat('disagg_victim_cache_cold_not_cached', 'cold collection pages not added to the victim cache during eviction'),
    DisaggStat('disagg_victim_cache_put_failures', 'failed page inserts into the victim cache'),
    DisaggStat('disagg_victim_cache_put_time', 'time spent adding pages to the victim cache (usecs)'),
    DisaggStat('disagg_victim_cache_put_time_max', 'maximum time spent adding a single page to the victim cache, reset per checkpoint (usecs)', 'no_clear,no_scale'),
    DisaggStat('disagg_victim_cache_puts', 'pages added to the victim cache'),

    ##########################################
    # Dhandle statistics
    ##########################################
    DhandleStat('dh_conn_handle_btree_count', 'btree connection data handles currently active', 'no_clear,no_scale'),
    DhandleStat('dh_conn_handle_checkpoint_count', 'checkpoint connection data handles currently active', 'no_clear,no_scale'),
    # dh_conn_handle_count = The sum of dh_conn_handle_{btree,table}_count.
    DhandleStat('dh_conn_handle_count', 'connection data handles currently active', 'no_clear,no_scale', otel_type='otel_gauge'),
    DhandleStat('dh_conn_handle_layered_count', 'Layered connection data handles currently active', 'no_clear,no_scale'),
    DhandleStat('dh_conn_handle_size', 'connection data handle size', 'no_clear,no_scale,size'),
    DhandleStat('dh_conn_handle_table_count', 'Table connection data handles currently active', 'no_clear,no_scale'),
    DhandleStat('dh_session_handles', 'session dhandles swept'),
    DhandleStat('dh_session_sweeps', 'session sweep attempts'),
    # dh_sweep_dead_close formerly called dh_sweep_close.
    DhandleStat('dh_sweep_dead_close', 'connection sweep dead dhandles closed'),
    DhandleStat('dh_sweep_expired_close', 'connection sweep expired dhandles closed'),
    DhandleStat('dh_sweep_ingest_close', 'connection sweep ingest dhandles closed after checkpoint coverage'),
    # Note dh_sweep_total_close = dh_sweep_dead_close + dh_sweep_expired_close
    DhandleStat('dh_sweep_ref', 'connection sweep candidate became referenced'),
    DhandleStat('dh_sweep_remove', 'connection sweep dhandles removed from hash list'),
    DhandleStat('dh_sweep_skip_ckpt', 'connection sweeps skipped due to checkpoint gathering handles'),
    DhandleStat('dh_sweep_tod', 'connection sweep time-of-death sets'),
    DhandleStat('dh_sweeps', 'connection sweeps'),

    ##########################################
    # Layered table statistics
    ##########################################
    LayeredStat('layered_table_manager_checkpoints_disagg_pick_up_follower', 'number of checkpoints picked up by a follower'),
    LayeredStat('layered_table_manager_tables', 'the number of tables the layered table manager has open'),

    ##########################################
    # Live Restore statistics
    ##########################################
    LiveRestoreStat('live_restore_bytes_copied', 'number of bytes copied from the source to the destination', 'size'),
    LiveRestoreStat('live_restore_hist_source_read_latency_gt1000', 'source read latency histogram (bucket 9) - 1000ms+'),
    LiveRestoreStat('live_restore_hist_source_read_latency_lt2', 'source read latency histogram (bucket 1) - 0-1ms'),
    LiveRestoreStat('live_restore_hist_source_read_latency_lt5', 'source read latency histogram (bucket 2) - 2-4ms'),
    LiveRestoreStat('live_restore_hist_source_read_latency_lt10', 'source read latency histogram (bucket 3) - 5-9ms'),
    LiveRestoreStat('live_restore_hist_source_read_latency_lt50', 'source read latency histogram (bucket 4) - 10-49ms'),
    LiveRestoreStat('live_restore_hist_source_read_latency_lt100', 'source read latency histogram (bucket 5) - 50-99ms'),
    LiveRestoreStat('live_restore_hist_source_read_latency_lt250', 'source read latency histogram (bucket 6) - 100-249ms'),
    LiveRestoreStat('live_restore_hist_source_read_latency_lt500', 'source read latency histogram (bucket 7) - 250-499ms'),
    LiveRestoreStat('live_restore_hist_source_read_latency_lt1000', 'source read latency histogram (bucket 8) - 500-999ms'),
    LiveRestoreStat('live_restore_hist_source_read_latency_total_msecs', 'source read latency histogram total (msecs)'),
    LiveRestoreStat('live_restore_source_read_count', 'number of reads from the source database'),
    LiveRestoreStat('live_restore_state', 'state', 'no_clear,no_scale'),
    LiveRestoreStat('live_restore_work_remaining', 'number of files remaining for migration completion', 'no_clear,no_scale'),

    ##########################################
    # Load Control statistics
    ##########################################
    LoadControlStat('read_load', 'read load at the system level', 'no_clear,no_scale'),
    LoadControlStat('read_reject_count', 'number of read operations rejected due to load control'),
    LoadControlStat('write_load', 'write load at the system level', 'no_clear,no_scale'),
    LoadControlStat('write_reject_count', 'number of write operations rejected due to load control'),

    ##########################################
    # Locking statistics
    ##########################################
    LockStat('lock_btree_page_count', 'btree page lock acquisitions'),
    LockStat('lock_btree_page_wait_application', 'btree page lock application thread wait time (usecs)'),
    LockStat('lock_btree_page_wait_internal', 'btree page lock internal thread wait time (usecs)'),
    LockStat('lock_checkpoint_count', 'checkpoint lock acquisitions'),
    LockStat('lock_checkpoint_wait_application', 'checkpoint lock application thread wait time (usecs)'),
    LockStat('lock_checkpoint_wait_internal', 'checkpoint lock internal thread wait time (usecs)'),
    LockStat('lock_dhandle_read_count', 'dhandle read lock acquisitions'),
    LockStat('lock_dhandle_wait_application', 'dhandle lock application thread time waiting (usecs)'),
    LockStat('lock_dhandle_wait_internal', 'dhandle lock internal thread time waiting (usecs)'),
    LockStat('lock_dhandle_write_count', 'dhandle write lock acquisitions'),
    LockStat('lock_metadata_count', 'metadata lock acquisitions'),
    LockStat('lock_metadata_wait_application', 'metadata lock application thread wait time (usecs)'),
    LockStat('lock_metadata_wait_internal', 'metadata lock internal thread wait time (usecs)'),
    LockStat('lock_schema_count', 'schema lock acquisitions'),
    LockStat('lock_schema_wait_application', 'schema lock application thread wait time (usecs)'),
    LockStat('lock_schema_wait_internal', 'schema lock internal thread wait time (usecs)'),
    LockStat('lock_table_read_count', 'table read lock acquisitions'),
    LockStat('lock_table_wait_application', 'table lock application thread time waiting for the table lock (usecs)'),
    LockStat('lock_table_wait_internal', 'table lock internal thread time waiting for the table lock (usecs)'),
    LockStat('lock_table_write_count', 'table write lock acquisitions'),
    LockStat('lock_truncate_list_read_count', 'truncate list read lock acquisitions'),
    LockStat('lock_truncate_list_wait_application', 'truncate list lock application thread wait time (usecs)'),
    LockStat('lock_truncate_list_wait_internal', 'truncate list lock internal thread wait time (usecs)'),
    LockStat('lock_truncate_list_write_count', 'truncate list write lock acquisitions'),
    LockStat('lock_txn_global_read_count', 'txn global read lock acquisitions'),
    LockStat('lock_txn_global_wait_application', 'txn global lock application thread time waiting (usecs)'),
    LockStat('lock_txn_global_wait_internal', 'txn global lock internal thread time waiting (usecs)'),
    LockStat('lock_txn_global_write_count', 'txn global write lock acquisitions'),

    ##########################################
    # Logging statistics
    ##########################################
    LogStat('log_buffer_size', 'total log buffer size', 'no_clear,no_scale,size'),
    LogStat('log_bytes_payload', 'log bytes of payload data', 'size'),
    LogStat('log_bytes_written', 'log bytes written', 'size'),
    LogStat('log_close_yields', 'yields waiting for previous log file close'),
    LogStat('log_compress_len', 'total size of compressed records', 'size'),
    LogStat('log_compress_mem', 'total in-memory size of compressed records', 'size'),
    LogStat('log_compress_small', 'log records too small to compress'),
    LogStat('log_compress_write_fails', 'log records not compressed'),
    LogStat('log_compress_writes', 'log records compressed'),
    LogStat('log_flush', 'log flush operations'),
    LogStat('log_force_remove_sleep', 'force log remove time sleeping (usecs)'),
    LogStat('log_force_write', 'log force write operations'),
    LogStat('log_force_write_skip', 'log force write operations skipped'),
    LogStat('log_max_filesize', 'maximum log file size', 'no_clear,no_scale,size'),
    LogStat('log_prealloc_files', 'pre-allocated log files prepared'),
    LogStat('log_prealloc_max', 'number of pre-allocated log files to create', 'no_clear,no_scale'),
    LogStat('log_prealloc_missed', 'pre-allocated log files not ready and missed'),
    LogStat('log_prealloc_used', 'pre-allocated log files used'),
    LogStat('log_release_write_lsn', 'log release advances write LSN'),
    LogStat('log_scan_records', 'records processed by log scan'),
    LogStat('log_scan_rereads', 'log scan records requiring two reads'),
    LogStat('log_scans', 'log scan operations'),
    LogStat('log_slot_active_closed', 'slot join found active slot closed'),
    LogStat('log_slot_close_race', 'slot close lost race'),
    LogStat('log_slot_close_unbuf', 'slot close unbuffered waits'),
    LogStat('log_slot_closes', 'slot closures'),
    LogStat('log_slot_coalesced', 'written slots coalesced'),
    LogStat('log_slot_consolidated', 'logging bytes consolidated', 'size'),
    LogStat('log_slot_immediate', 'slot join calls did not yield'),
    LogStat('log_slot_no_free_slots', 'slot transitions unable to find free slot'),
    LogStat('log_slot_races', 'slot join atomic update races'),
    LogStat('log_slot_switch_busy', 'busy returns attempting to switch slots'),
    LogStat('log_slot_unbuffered', 'slot unbuffered writes'),
    LogStat('log_slot_yield', 'slot join calls yielded'),
    LogStat('log_slot_yield_close', 'slot join calls found active slot closed'),
    LogStat('log_slot_yield_duration', 'slot joins yield time (usecs)', 'no_clear,no_scale'),
    LogStat('log_slot_yield_race', 'slot join calls atomic updates raced'),
    LogStat('log_slot_yield_sleep', 'slot join calls slept'),
    LogStat('log_sync', 'log sync operations'),
    LogStat('log_sync_dir', 'log sync_dir operations'),
    LogStat('log_sync_dir_duration', 'log sync_dir time duration (usecs)', 'no_clear,no_scale'),
    LogStat('log_sync_duration', 'log sync time duration (usecs)', 'no_clear,no_scale'),
    LogStat('log_write_lsn', 'log server thread advances write LSN'),
    LogStat('log_write_lsn_skip', 'log server thread write LSN walk skipped'),
    LogStat('log_writes', 'log write operations'),
    LogStat('log_zero_fills', 'log files manually zero-filled'),

    ##########################################
    # Performance Histogram Stats
    ##########################################
    PerfHistStat('perf_hist_bmread_latency_gt1000', 'block manager read latency histogram (bucket 9) - 1000ms+'),
    PerfHistStat('perf_hist_bmread_latency_lt2', 'block manager read latency histogram (bucket 1) - 0-1ms'),
    PerfHistStat('perf_hist_bmread_latency_lt5', 'block manager read latency histogram (bucket 2) - 2-4ms'),
    PerfHistStat('perf_hist_bmread_latency_lt10', 'block manager read latency histogram (bucket 3) - 5-9ms'),
    PerfHistStat('perf_hist_bmread_latency_lt50', 'block manager read latency histogram (bucket 4) - 10-49ms'),
    PerfHistStat('perf_hist_bmread_latency_lt100', 'block manager read latency histogram (bucket 5) - 50-99ms'),
    PerfHistStat('perf_hist_bmread_latency_lt250', 'block manager read latency histogram (bucket 6) - 100-249ms'),
    PerfHistStat('perf_hist_bmread_latency_lt500', 'block manager read latency histogram (bucket 7) - 250-499ms'),
    PerfHistStat('perf_hist_bmread_latency_lt1000', 'block manager read latency histogram (bucket 8) - 500-999ms'),
    PerfHistStat('perf_hist_bmread_latency_total_msecs', 'block manager read latency histogram total (msecs)'),
    PerfHistStat('perf_hist_bmwrite_latency_gt1000', 'block manager write latency histogram (bucket 9) - 1000ms+'),
    PerfHistStat('perf_hist_bmwrite_latency_lt2', 'block manager write latency histogram (bucket 1) - 0-1ms'),
    PerfHistStat('perf_hist_bmwrite_latency_lt5', 'block manager write latency histogram (bucket 2) - 2-4ms'),
    PerfHistStat('perf_hist_bmwrite_latency_lt10', 'block manager write latency histogram (bucket 3) - 5-9ms'),
    PerfHistStat('perf_hist_bmwrite_latency_lt50', 'block manager write latency histogram (bucket 4) - 10-49ms'),
    PerfHistStat('perf_hist_bmwrite_latency_lt100', 'block manager write latency histogram (bucket 5) - 50-99ms'),
    PerfHistStat('perf_hist_bmwrite_latency_lt250', 'block manager write latency histogram (bucket 6) - 100-249ms'),
    PerfHistStat('perf_hist_bmwrite_latency_lt500', 'block manager write latency histogram (bucket 7) - 250-499ms'),
    PerfHistStat('perf_hist_bmwrite_latency_lt1000', 'block manager write latency histogram (bucket 8) - 500-999ms'),
    PerfHistStat('perf_hist_bmwrite_latency_total_msecs', 'block manager write latency histogram total (msecs)'),
    PerfHistStat('perf_hist_disaggbmread_latency_gt10000', 'disagg block manager read latency histogram (bucket 8) - 10000us+'),
    PerfHistStat('perf_hist_disaggbmread_latency_lt100', 'disagg block manager read latency histogram (bucket 1) - 50-99us'),
    PerfHistStat('perf_hist_disaggbmread_latency_lt250', 'disagg block manager read latency histogram (bucket 2) - 100-249us'),
    PerfHistStat('perf_hist_disaggbmread_latency_lt500', 'disagg block manager read latency histogram (bucket 3) - 250-499us'),
    PerfHistStat('perf_hist_disaggbmread_latency_lt1000', 'disagg block manager read latency histogram (bucket 4) - 500-999us'),
    PerfHistStat('perf_hist_disaggbmread_latency_lt2500', 'disagg block manager read latency histogram (bucket 5) - 1000-2499us'),
    PerfHistStat('perf_hist_disaggbmread_latency_lt5000', 'disagg block manager read latency histogram (bucket 6) - 2500-4999us'),
    PerfHistStat('perf_hist_disaggbmread_latency_lt10000', 'disagg block manager read latency histogram (bucket 7) - 5000-9999us'),
    PerfHistStat('perf_hist_disaggbmread_latency_total_usecs', 'disagg block manager read latency histogram total (usecs)'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_gt10000', 'disagg block manager write latency histogram (bucket 8) - 10000us+'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_lt100', 'disagg block manager write latency histogram (bucket 1) - 50-99us'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_lt250', 'disagg block manager write latency histogram (bucket 2) - 100-249us'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_lt500', 'disagg block manager write latency histogram (bucket 3) - 250-499us'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_lt1000', 'disagg block manager write latency histogram (bucket 4) - 500-999us'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_lt2500', 'disagg block manager write latency histogram (bucket 5) - 1000-2499us'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_lt5000', 'disagg block manager write latency histogram (bucket 6) - 2500-4999us'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_lt10000', 'disagg block manager write latency histogram (bucket 7) - 5000-9999us'),
    PerfHistStat('perf_hist_disaggbmwrite_latency_total_usecs', 'disagg block manager write latency histogram total (usecs)'),
    PerfHistStat('perf_hist_fsread_latency_gt1000', 'file system read latency histogram (bucket 9) - 1000ms+', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_lt2', 'file system read latency histogram (bucket 1) - 0-1ms', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_lt5', 'file system read latency histogram (bucket 2) - 2-4ms', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_lt10', 'file system read latency histogram (bucket 3) - 5-9ms', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_lt50', 'file system read latency histogram (bucket 4) - 10-49ms', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_lt100', 'file system read latency histogram (bucket 5) - 50-99ms', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_lt250', 'file system read latency histogram (bucket 6) - 100-249ms', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_lt500', 'file system read latency histogram (bucket 7) - 250-499ms', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_lt1000', 'file system read latency histogram (bucket 8) - 500-999ms', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fsread_latency_total_msecs', 'file system read latency histogram total (msecs)', '', 'otel_histogram'),
    PerfHistStat('perf_hist_fswrite_latency_gt1000', 'file system write latency histogram (bucket 9) - 1000ms+'),
    PerfHistStat('perf_hist_fswrite_latency_lt2', 'file system write latency histogram (bucket 1) - 0-1ms'),
    PerfHistStat('perf_hist_fswrite_latency_lt5', 'file system write latency histogram (bucket 2) - 2-4ms'),
    PerfHistStat('perf_hist_fswrite_latency_lt10', 'file system write latency histogram (bucket 3) - 5-9ms'),
    PerfHistStat('perf_hist_fswrite_latency_lt50', 'file system write latency histogram (bucket 4) - 10-49ms'),
    PerfHistStat('perf_hist_fswrite_latency_lt100', 'file system write latency histogram (bucket 5) - 50-99ms'),
    PerfHistStat('perf_hist_fswrite_latency_lt250', 'file system write latency histogram (bucket 6) - 100-249ms'),
    PerfHistStat('perf_hist_fswrite_latency_lt500', 'file system write latency histogram (bucket 7) - 250-499ms'),
    PerfHistStat('perf_hist_fswrite_latency_lt1000', 'file system write latency histogram (bucket 8) - 500-999ms'),
    PerfHistStat('perf_hist_fswrite_latency_total_msecs', 'file system write latency histogram total (msecs)'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_gt10000', 'internal page deltas reconstruct latency histogram (bucket 8) - 10000us+'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_lt100', 'internal page deltas reconstruct latency histogram (bucket 1) - 0-100us'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_lt250', 'internal page deltas reconstruct latency histogram (bucket 2) - 100-249us'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_lt500', 'internal page deltas reconstruct latency histogram (bucket 3) - 250-499us'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_lt1000', 'internal page deltas reconstruct latency histogram (bucket 4) - 500-999us'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_lt2500', 'internal page deltas reconstruct latency histogram (bucket 5) - 1000-2499us'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_lt5000', 'internal page deltas reconstruct latency histogram (bucket 6) - 2500-4999us'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_lt10000', 'internal page deltas reconstruct latency histogram (bucket 7) - 5000-9999us'),
    PerfHistStat('perf_hist_internal_reconstruct_latency_total_usecs', 'internal page deltas reconstruct latency histogram total (usecs)'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_gt10000', 'leaf page deltas reconstruct latency histogram (bucket 8) - 10000us+'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_lt100', 'leaf page deltas reconstruct latency histogram (bucket 1) - 0-100us'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_lt250', 'leaf page deltas reconstruct latency histogram (bucket 2) - 100-249us'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_lt500', 'leaf page deltas reconstruct latency histogram (bucket 3) - 250-499us'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_lt1000', 'leaf page deltas reconstruct latency histogram (bucket 4) - 500-999us'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_lt2500', 'leaf page deltas reconstruct latency histogram (bucket 5) - 1000-2499us'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_lt5000', 'leaf page deltas reconstruct latency histogram (bucket 6) - 2500-4999us'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_lt10000', 'leaf page deltas reconstruct latency histogram (bucket 7) - 5000-9999us'),
    PerfHistStat('perf_hist_leaf_reconstruct_latency_total_usecs', 'leaf page deltas reconstruct latency histogram total (usecs)'),
    PerfHistStat('perf_hist_opread_latency_gt10000', 'operation read latency histogram (bucket 8) - 10000us+'),
    PerfHistStat('perf_hist_opread_latency_lt100', 'operation read latency histogram (bucket 1) - 0-100us'),
    PerfHistStat('perf_hist_opread_latency_lt250', 'operation read latency histogram (bucket 2) - 100-249us'),
    PerfHistStat('perf_hist_opread_latency_lt500', 'operation read latency histogram (bucket 3) - 250-499us'),
    PerfHistStat('perf_hist_opread_latency_lt1000', 'operation read latency histogram (bucket 4) - 500-999us'),
    PerfHistStat('perf_hist_opread_latency_lt2500', 'operation read latency histogram (bucket 5) - 1000-2499us'),
    PerfHistStat('perf_hist_opread_latency_lt5000', 'operation read latency histogram (bucket 6) - 2500-4999us'),
    PerfHistStat('perf_hist_opread_latency_lt10000', 'operation read latency histogram (bucket 7) - 5000-9999us'),
    PerfHistStat('perf_hist_opread_latency_total_usecs', 'operation read latency histogram total (usecs)'),
    PerfHistStat('perf_hist_opwrite_latency_gt10000', 'operation write latency histogram (bucket 8) - 10000us+'),
    PerfHistStat('perf_hist_opwrite_latency_lt100', 'operation write latency histogram (bucket 1) - 0-100us'),
    PerfHistStat('perf_hist_opwrite_latency_lt250', 'operation write latency histogram (bucket 2) - 100-249us'),
    PerfHistStat('perf_hist_opwrite_latency_lt500', 'operation write latency histogram (bucket 3) - 250-499us'),
    PerfHistStat('perf_hist_opwrite_latency_lt1000', 'operation write latency histogram (bucket 4) - 500-999us'),
    PerfHistStat('perf_hist_opwrite_latency_lt2500', 'operation write latency histogram (bucket 5) - 1000-2499us'),
    PerfHistStat('perf_hist_opwrite_latency_lt5000', 'operation write latency histogram (bucket 6) - 2500-4999us'),
    PerfHistStat('perf_hist_opwrite_latency_lt10000', 'operation write latency histogram (bucket 7) - 5000-9999us'),
    PerfHistStat('perf_hist_opwrite_latency_total_usecs', 'operation write latency histogram total (usecs)'),

    ##########################################
    # Prefetch statistics
    ##########################################
    PrefetchStat('prefetch_attempts', 'pre-fetch attempted, session has pre-fetching enabled'),
    PrefetchStat('prefetch_attempts_succeeded', 'pre-fetch session check passed, pre-fetch work issued to btree'),
    PrefetchStat('prefetch_disk_one', 'pre-fetch not triggered after single disk read'),
    PrefetchStat('prefetch_pages_fail', 'pre-fetch page not on disk when reading'),
    PrefetchStat('prefetch_pages_queued', 'pre-fetch pages queued'),
    PrefetchStat('prefetch_pages_read', 'pre-fetch pages read in background'),
    PrefetchStat('prefetch_skipped_disk_read_count', 'pre-fetch not triggered due to disk read count'),
    PrefetchStat('prefetch_skipped_error_ok', 'pre-fetch skipped reading in a page due to harmless error'),
    PrefetchStat('prefetch_skipped_internal_page', 'could not perform pre-fetch on internal page'),
    PrefetchStat('prefetch_skipped_internal_session', 'pre-fetch not triggered due to internal session'),
    PrefetchStat('prefetch_skipped_internal_split_gen', 'pre-fetch skipped traversal of internal page due to active split generation'),
    PrefetchStat('prefetch_skipped_no_flag_set', 'could not perform pre-fetch on ref without the pre-fetch flag set'),
    PrefetchStat('prefetch_skipped_no_valid_dhandle', 'pre-fetch not triggered as there is no valid dhandle'),
    PrefetchStat('prefetch_skipped_queue_full', 'pre-fetch not triggered, pre-fetch queue is full'),
    PrefetchStat('prefetch_skipped_same_ref', 'pre-fetch not repeating for recently pre-fetched ref'),
    PrefetchStat('prefetch_skipped_special_handle', 'pre-fetch not triggered due to special btree handle'),

    ##########################################
    # Reconciliation statistics
    ##########################################
    RecStat('rec_maximum_hs_wrapup_milliseconds', 'maximum milliseconds spent in moving updates to the history store in a reconciliation', 'no_clear,no_scale,size'),
    RecStat('rec_maximum_image_build_milliseconds', 'maximum milliseconds spent in building a disk image in a reconciliation', 'no_clear,no_scale,size'),
    RecStat('rec_maximum_milliseconds', 'maximum milliseconds spent in a reconciliation call', 'no_clear,no_scale,size'),
    RecStat('rec_pages_with_prepare', 'page reconciliation calls that resulted in values with prepared transaction metadata'),
    RecStat('rec_pages_with_ts', 'page reconciliation calls that resulted in values with timestamps'),
    RecStat('rec_pages_with_txn', 'page reconciliation calls that resulted in values with transaction ids'),
    RecStat('rec_split_stashed_bytes', 'split bytes currently awaiting free', 'no_clear,no_scale,size'),
    RecStat('rec_split_stashed_objects', 'split objects currently awaiting free', 'no_clear,no_scale'),

    ##########################################
    # Session operations
    ##########################################
    SessionOpStat('session_hs_verify_btrees_checked', 'history store verify number of btrees checked against the data store', 'no_clear,no_scale'),
    SessionOpStat('session_open', 'open session count', 'no_clear,no_scale'),
    SessionOpStat('session_query_ts', 'session query timestamp calls'),
    SessionOpStat('session_table_alter_fail', 'table alter failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_alter_skip', 'table alter unchanged and skipped', 'no_clear,no_scale'),
    SessionOpStat('session_table_alter_success', 'table alter successful calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_alter_trigger_checkpoint', 'table alter triggering checkpoint calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_compact_bytes_rewrite_inmem', 'table compact in-memory page footprint rewritten by compaction', 'no_clear,size'),
    SessionOpStat('session_table_compact_conflicting_checkpoint', 'table compact conflicted with checkpoint', 'no_clear,no_scale'),
    SessionOpStat('session_table_compact_dhandle_success', 'table compact dhandle successful calls', 'no_scale'),
    SessionOpStat('session_table_compact_eviction', 'table compact pulled into eviction', 'no_clear,no_scale'),
    SessionOpStat('session_table_compact_fail', 'table compact failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_compact_fail_cache_pressure', 'table compact failed calls due to cache pressure', 'no_clear,no_scale'),
    SessionOpStat('session_table_compact_passes', 'table compact passes', 'no_scale'),
    SessionOpStat('session_table_compact_running', 'table compact running', 'no_clear,no_scale'),
    SessionOpStat('session_table_compact_skipped', 'table compact skipped as process would not reduce file size', 'no_clear,no_scale'),
    SessionOpStat('session_table_compact_success', 'table compact successful calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_compact_timeout', 'table compact timeout', 'no_clear,no_scale'),
    SessionOpStat('session_table_create_fail', 'table create failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_create_import_fail', 'table create with import failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_create_import_repair', 'table create with import repair calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_create_import_success', 'table create with import successful calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_create_success', 'table create successful calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_drop_deferred', 'table drop deferred operations pending', 'no_clear,no_scale'),
    SessionOpStat('session_table_drop_deferred_applied', 'table drop deferred operations applied', 'no_clear,no_scale'),
    SessionOpStat('session_table_drop_fail', 'table drop failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_drop_success', 'table drop successful calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_publish_fail', 'table publish failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_publish_success', 'table publish successful calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_salvage_fail', 'table salvage failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_salvage_success', 'table salvage successful calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_truncate_fail', 'table truncate failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_truncate_success', 'table truncate successful calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_verify_fail', 'table verify failed calls', 'no_clear,no_scale'),
    SessionOpStat('session_table_verify_hs_keys_checked', 'table verify number of history store keys checked against the data store', 'no_clear,no_scale'),
    SessionOpStat('session_table_verify_success', 'table verify successful calls', 'no_clear,no_scale'),

    ##########################################
    # Thread Count statistics
    ##########################################
    ThreadStat('thread_fsync_active', 'active filesystem fsync calls','no_clear,no_scale'),
    ThreadStat('thread_read_active', 'active filesystem read calls','no_clear,no_scale'),
    ThreadStat('thread_write_active', 'active filesystem write calls','no_clear,no_scale'),

    ##########################################
    # Transaction statistics
    ##########################################
    TxnStat('txn_begin', 'transaction begins'),
    TxnStat('txn_commit', 'transactions committed'),
    TxnStat('txn_global_checkpoint_timestamp', 'transaction global checkpoint timestamp', 'no_clear,no_scale'),
    TxnStat('txn_global_durable_timestamp', 'transaction global durable timestamp', 'no_clear,no_scale'),
    TxnStat('txn_global_last_checkpoint_schema_epoch', 'transaction global last checkpoint disaggregated schema epoch', 'no_clear,no_scale'),
    TxnStat('txn_global_last_running_timestamp', 'transaction global last running timestamp', 'no_clear,no_scale'),
    TxnStat('txn_global_newest_timestamp', 'transaction global newest timestamp', 'no_clear,no_scale'),
    TxnStat('txn_global_oldest_timestamp', 'transaction global oldest timestamp', 'no_clear,no_scale'),
    TxnStat('txn_global_pinned_timestamp', 'transaction global pinned timestamp', 'no_clear,no_scale'),
    TxnStat('txn_global_stable_schema_epoch', 'transaction global stable disaggregated schema epoch', 'no_clear,no_scale'),
    TxnStat('txn_global_stable_timestamp', 'transaction global stable timestamp', 'no_clear,no_scale'),
    TxnStat('txn_global_version_cursor_timestamp', 'transaction global version cursor timestamp', 'no_clear,no_scale'),
    TxnStat('txn_hs_ckpt_duration', 'transaction checkpoint history store file duration (usecs)'),
    TxnStat('txn_pinned_checkpoint_range', 'transaction range of IDs currently pinned by a checkpoint', 'no_clear,no_scale'),
    TxnStat('txn_pinned_range', 'transaction range of IDs currently pinned', 'no_clear,no_scale'),
    TxnStat('txn_pinned_readers', 'transaction number of older readers older than oldest timestamp', 'no_clear,no_scale'),
    TxnStat('txn_pinned_timestamp_checkpoint_lag', 'transaction range of timestamps pinned by a checkpoint', 'no_clear,no_scale'),
    TxnStat('txn_pinned_timestamp_lag', 'transaction range of timestamps currently pinned', 'no_clear,no_scale'),
    TxnStat('txn_pinned_timestamp_oldest', 'transaction range of timestamps pinned by the oldest timestamp', 'no_clear,no_scale'),
    TxnStat('txn_pinned_timestamp_reader_lag', 'transaction range of timestamps pinned by the oldest active read timestamp', 'no_clear,no_scale'),
    TxnStat('txn_prepare', 'prepared transactions'),
    TxnStat('txn_prepare_active', 'prepared transactions currently active'),
    TxnStat('txn_prepare_commit', 'prepared transactions committed'),
    TxnStat('txn_prepare_rollback', 'prepared transactions rolled back'),
    TxnStat('txn_prepared_updates', 'Number of prepared updates'),
    TxnStat('txn_prepared_updates_committed', 'Number of prepared updates committed'),
    TxnStat('txn_prepared_updates_key_repeated', 'Number of prepared updates repeated on the same key'),
    TxnStat('txn_prepared_updates_rolledback', 'Number of prepared updates rolled back'),
    TxnStat('txn_query_ts', 'query timestamp calls'),
    TxnStat('txn_rollback', 'transactions rolled back'),
    TxnStat('txn_rollback_oldest_id', 'oldest transaction ID rolled back for eviction'),
    TxnStat('txn_rollback_oldest_pinned', 'oldest pinned transaction ID rolled back for eviction'),
    TxnStat('txn_rollback_stepdown', 'write transactions rolled back for straddling the step-down timestamp setting boundary'),
    TxnStat('txn_rollback_to_stable_running', 'transaction rollback to stable currently running', 'no_clear,no_scale'),
    TxnStat('txn_rollback_too_large_for_cache',
        'transactions rolled back because their own dirty content exceeds the eviction updates or dirty trigger'),
    TxnStat('txn_rts', 'rollback to stable calls'),
    TxnStat('txn_rts_pages_visited', 'rollback to stable pages visited'),
    TxnStat('txn_rts_tree_walk_skip_pages', 'rollback to stable tree walk skipping pages'),
    TxnStat('txn_rts_upd_aborted', 'rollback to stable updates aborted'),
    TxnStat('txn_rts_upd_aborted_dryrun', 'rollback to stable updates that would have been aborted in non-dryrun mode'),
    TxnStat('txn_sessions_walked', 'sessions scanned in each walk of concurrent sessions'),
    TxnStat('txn_set_ts', 'set timestamp calls'),
    TxnStat('txn_set_ts_durable', 'set timestamp durable calls'),
    TxnStat('txn_set_ts_durable_upd', 'set timestamp durable updates'),
    TxnStat('txn_set_ts_force', 'set timestamp force calls'),
    TxnStat('txn_set_ts_oldest', 'set timestamp oldest calls'),
    TxnStat('txn_set_ts_oldest_upd', 'set timestamp oldest updates'),
    TxnStat('txn_set_ts_out_of_order', 'set timestamp global oldest timestamp set to be more recent than the global stable timestamp'),
    TxnStat('txn_set_ts_stable', 'set timestamp stable calls'),
    TxnStat('txn_set_ts_stable_disagg_epoch', 'set timestamp stable disaggregated schema epoch calls'),
    TxnStat('txn_set_ts_stable_disagg_epoch_upd', 'set timestamp stable disaggregated schema epoch updates'),
    TxnStat('txn_set_ts_stable_upd', 'set timestamp stable updates'),
    TxnStat('txn_stepdown_epoch_set', 'step-down disaggregated schema epoch is currently set', 'no_clear,no_scale'),
    TxnStat('txn_stepdown_ts_set', 'step-down timestamp is currently set', 'no_clear,no_scale'),
    TxnStat('txn_timestamp_oldest_active_read', 'transaction read timestamp of the oldest active reader', 'no_clear,no_scale'),
    TxnStat('txn_truncate_dirty_cache_rollback', 'truncate operations rolled back because they pinned too much dirty cache'),
    TxnStat('txn_walk_sessions', 'transaction walk of concurrent sessions'),

    ##########################################
    # Verify statistics
    ##########################################
    VerifyStat('verify_block_addresses', 'block addresses verified', otel_type='otel_counter'),
    VerifyStat('verify_btrees', 'btrees verified', otel_type='otel_counter'),
    VerifyStat('verify_bytes', 'bytes verified', otel_type='otel_counter'),
    VerifyStat('verify_disagg_bm_time', 'disaggregated storage block manager time (usecs)', otel_type='otel_counter'),
    VerifyStat('verify_dsk_image_time', 'disk image time (usecs)', otel_type='otel_counter'),
    VerifyStat('verify_dsk_images', 'disk images verified', otel_type='otel_counter'),
    VerifyStat('verify_hs_keys', 'history store keys verified', otel_type='otel_counter'),
    VerifyStat('verify_hs_time', 'history store time (usecs)', otel_type='otel_counter'),
    VerifyStat('verify_keys', 'keys verified', otel_type='otel_counter'),
    VerifyStat('verify_overflow', 'overflow items verified', otel_type='otel_counter'),
    VerifyStat('verify_pages', 'pages verified', otel_type='otel_counter'),
    VerifyStat('verify_row_key_order_time', 'row key order time (usecs)', otel_type='otel_counter'),
    VerifyStat('verify_state', 'progress state', 'no_clear,no_scale', otel_type='otel_gauge'),

    ##########################################
    # Yield statistics
    ##########################################
    YieldStat('application_cache_interruptible_ops', 'application thread operations waiting for interruptible cache eviction'),
    YieldStat('application_cache_interruptible_time', 'application thread time waiting for interruptible cache eviction (usecs)'),
    YieldStat('application_cache_ops', 'application thread operations waiting for cache'),
    YieldStat('application_cache_time', 'application thread time waiting for cache (usecs)'),
    YieldStat('application_cache_uninterruptible_ops', 'application thread operations waiting for mandatory cache eviction'),
    YieldStat('application_cache_uninterruptible_time', 'application thread time waiting for mandatory cache eviction (usecs)'),
    YieldStat('application_evict_checkpoint_snapshot', 'application thread eviction used the published checkpoint snapshot for visibility'),
    YieldStat('application_evict_snapshot_refreshed', 'application thread snapshot refreshed for eviction'),
    YieldStat('child_modify_blocked_page', 'page reconciliation yielded due to child modification'),
    YieldStat('dhandle_lock_blocked', 'data handle lock yielded'),
    YieldStat('page_busy_blocked', 'page acquire busy blocked'),
    YieldStat('page_del_rollback_blocked', 'page delete rollback time sleeping for state change (usecs)'),
    YieldStat('page_forcible_evict_blocked', 'page acquire eviction blocked'),
    YieldStat('page_index_slot_ref_blocked', 'get reference for page index and slot time sleeping (usecs)'),
    YieldStat('page_locked_blocked', 'page acquire locked blocked'),
    YieldStat('page_read_blocked', 'page acquire read blocked'),
    YieldStat('page_read_skip_deleted', 'pages skipped during read due to deleted state'),
    YieldStat('page_sleep', 'page acquire time sleeping (usecs)'),
    YieldStat('page_split_restart', 'page split and restart read'),
    YieldStat('prepared_transition_blocked_page', 'page access yielded due to prepare state change'),
    YieldStat('txn_release_blocked', 'connection close blocked waiting for transaction state stabilization'),
]

##########################################
# Data source statistics
##########################################
dsrc_stats = [
    ##########################################
    # Block manager statistics
    ##########################################
    BlockStat('allocation_size', 'file allocation unit size', 'max_aggregate,no_scale,size'),
    BlockStat('block_alloc', 'blocks allocated'),
    BlockStat('block_checkpoint_size', 'checkpoint size', 'no_scale,size'),
    BlockStat('block_extension', 'allocations requiring file extension'),
    BlockStat('block_free', 'blocks freed'),
    BlockStat('block_magic', 'file magic number', 'max_aggregate,no_scale'),
    BlockStat('block_major', 'file major version number', 'max_aggregate,no_scale'),
    BlockStat('block_minor', 'minor version number', 'max_aggregate,no_scale'),
    BlockStat('block_reuse_bytes', 'file bytes available for reuse', 'no_scale,size'),
    BlockStat('block_size', 'file size in bytes', 'no_scale,size'),

    ##########################################
    # Btree statistics
    ##########################################
    BtreeStat('btree_checkpoint_generation', 'btree checkpoint generation', 'no_clear,no_scale'),
    BtreeStat('btree_checkpoint_pages_reconciled', 'btree number of pages reconciled during checkpoint', 'no_clear,no_scale'),
    BtreeStat('btree_checkpoint_reconcile_duration', 'time spent walking the tree for checkpoint including dirty page reconciliation time (usecs)', 'no_clear,no_scale'),
    BtreeStat('btree_clean_checkpoint_timer', 'btree clean tree checkpoint expiration time', 'no_clear,no_scale'),
    BtreeStat('btree_column_deleted', 'column-store variable-size deleted values', 'no_scale,tree_walk'),
    BtreeStat('btree_column_internal', 'column-store internal pages', 'no_scale,tree_walk'),
    BtreeStat('btree_column_rle', 'column-store variable-size RLE encoded values', 'no_scale,tree_walk'),
    BtreeStat('btree_column_variable', 'column-store variable-size leaf pages', 'no_scale,tree_walk'),
    BtreeStat('btree_compact_bytes_rewritten_expected', 'btree expected number of compact bytes rewritten', 'no_clear,no_scale'),
    BtreeStat('btree_compact_pages_reviewed', 'btree compact pages reviewed', 'no_clear,no_scale'),
    BtreeStat('btree_compact_pages_rewritten', 'btree compact pages rewritten', 'no_clear,no_scale'),
    BtreeStat('btree_compact_pages_rewritten_expected', 'btree expected number of compact pages rewritten', 'no_clear,no_scale'),
    BtreeStat('btree_compact_pages_selected_inmem', 'btree compact in-memory pages selected for rewrite', 'no_clear,no_scale'),
    BtreeStat('btree_compact_pages_skipped', 'btree compact pages skipped', 'no_clear,no_scale'),
    BtreeStat('btree_compact_skipped', 'btree skipped by compaction as process would not reduce size', 'no_clear,no_scale'),
    BtreeStat('btree_entries', 'number of key/value pairs', 'no_scale,tree_walk'),
    BtreeStat('btree_fixed_len', 'fixed-record size', 'max_aggregate,no_scale,size'),
    BtreeStat('btree_maximum_depth', 'maximum tree depth', 'max_aggregate,no_scale'),
    BtreeStat('btree_maxintlpage', 'maximum internal page size', 'max_aggregate,no_scale,size'),
    BtreeStat('btree_maxleafkey', 'maximum leaf page key size', 'max_aggregate,no_scale,size'),
    BtreeStat('btree_maxleafpage', 'maximum leaf page size', 'max_aggregate,no_scale,size'),
    BtreeStat('btree_maxleafvalue', 'maximum leaf page value size', 'max_aggregate,no_scale,size'),
    BtreeStat('btree_obsolete_ondisk_kv_analyzed', 'pages analyzed for obsolete on-disk key/value pairs', 'no_scale,tree_walk'),
    BtreeStat('btree_obsolete_ondisk_kv_bytes', 'obsolete on-disk key/value bytes', 'no_scale,size,tree_walk'),
    BtreeStat('btree_obsolete_ondisk_kv_bytes_mixed', 'obsolete on-disk key/value bytes on mixed pages', 'no_scale,size,tree_walk'),
    BtreeStat('btree_obsolete_ondisk_kv_pages', 'pages with obsolete on-disk key/value pairs', 'no_scale,tree_walk'),
    BtreeStat('btree_overflow', 'overflow pages', 'no_scale,tree_walk'),
    BtreeStat('btree_row_empty_values', 'row-store empty values', 'no_scale,tree_walk'),
    BtreeStat('btree_row_internal', 'row-store internal pages', 'no_scale,tree_walk'),
    BtreeStat('btree_row_leaf', 'row-store leaf pages', 'no_scale,tree_walk'),
    BtreeStat('btree_row_leaf_avg_entries', 'row-store leaf page recent average entries (EWMA), or UINT64_MAX if never tracked and awaiting a tree-walk correction', 'no_scale'),
    BtreeStat('btree_row_leaf_pages', 'row-store leaf pages (approximate, incremental), or UINT64_MAX if never tracked and awaiting a tree-walk correction', 'no_scale'),

    ##########################################
    # Btree size summary statistics (opt-in, accumulated by a debug=(size_stats) cursor scan)
    ##########################################
    BtreeSizeStat('btree_size_deleted_key_bytes', 'deleted key bytes', 'no_scale,size'),
    BtreeSizeStat('btree_size_deleted_key_count', 'deleted key count', 'no_scale'),
    BtreeSizeStat('btree_size_deleted_value_bytes', 'deleted value bytes', 'no_scale,size'),
    BtreeSizeStat('btree_size_deleted_value_count', 'deleted value count', 'no_scale'),
    BtreeSizeStat('btree_size_internal_bytes', 'internal page bytes', 'no_scale,size'),
    BtreeSizeStat('btree_size_internal_pages', 'internal pages', 'no_scale'),
    BtreeSizeStat('btree_size_key_bytes', 'key bytes', 'no_scale,size'),
    BtreeSizeStat('btree_size_key_count', 'key count', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_bytes', 'leaf page bytes', 'no_scale,size'),
    BtreeSizeStat('btree_size_leaf_hist_0', 'leaf page-size histogram bucket 0', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_1', 'leaf page-size histogram bucket 1', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_2', 'leaf page-size histogram bucket 2', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_3', 'leaf page-size histogram bucket 3', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_4', 'leaf page-size histogram bucket 4', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_5', 'leaf page-size histogram bucket 5', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_6', 'leaf page-size histogram bucket 6', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_7', 'leaf page-size histogram bucket 7', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_8', 'leaf page-size histogram bucket 8 (>= pre-compression leaf page budget)', 'no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_buckets', 'leaf page-size histogram bucket count', 'max_aggregate,no_scale'),
    BtreeSizeStat('btree_size_leaf_hist_ceiling', 'leaf page-size histogram ceiling', 'max_aggregate,no_scale,size'),
    BtreeSizeStat('btree_size_leaf_pages', 'leaf pages', 'no_scale'),
    BtreeSizeStat('btree_size_no_image_pages', 'pages skipped for having no on-disk image', 'no_scale'),
    BtreeSizeStat('btree_size_overflow_bytes', 'overflow page bytes', 'no_scale,size'),
    BtreeSizeStat('btree_size_overflow_pages', 'overflow pages', 'no_scale'),
    BtreeSizeStat('btree_size_value_bytes', 'value bytes', 'no_scale,size'),
    BtreeSizeStat('btree_size_value_count', 'value count', 'no_scale'),

    ##########################################
    # Eviction statistics
    ##########################################
    EvictStat('eviction_fail', 'data source pages selected for eviction unable to be evicted'),
    EvictStat('eviction_walk_passes', 'eviction walk passes of a file'),

    ##########################################
    # Cache content statistics
    ##########################################
    EvictCacheWalkStat('cache_state_avg_unvisited_age', 'Average time in cache for pages that have not been visited by the eviction server', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_avg_visited_age', 'Average time in cache for pages that have been visited by the eviction server', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_avg_written_size', 'Average on-disk page image size seen', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_gen_avg_gap', 'Average difference between current eviction generation when the page was last considered', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_gen_current', 'Current eviction generation', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_gen_max_gap', 'Maximum difference between current eviction generation when the page was last considered', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_max_pagesize', 'Maximum page size seen', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_memory', 'Pages created in memory and never written', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_min_written_size', 'Minimum on-disk page image size seen', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_not_queueable', 'Pages that could not be queued for eviction', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_pages', 'Total number of pages currently in cache', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_pages_clean', 'Clean pages currently in cache', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_pages_dirty', 'Dirty pages currently in cache', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_pages_internal', 'Internal pages currently in cache', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_pages_leaf', 'Leaf pages currently in cache', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_queued', 'Pages currently queued for eviction', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_refs_skipped', 'Refs skipped during cache traversal', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_root_entries', 'Entries in the root page', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_root_size', 'Size of the root page', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_smaller_alloc_size', 'On-disk page image sizes smaller than a single allocation unit', 'no_clear,no_scale'),
    EvictCacheWalkStat('cache_state_unvisited_count', 'Number of pages never visited by eviction server', 'no_clear,no_scale'),

    ##########################################
    # Compression statistics
    ##########################################
    CompressStat('compress_precomp_intl_max_page_size', 'compressed page maximum internal page size prior to compression', 'no_clear,no_scale,size'),
    CompressStat('compress_precomp_leaf_max_page_size', 'compressed page maximum leaf page size prior to compression', 'no_clear,no_scale,size'),
    CompressStat('compress_read', 'pages read from disk'),
    # dist/stat.py sorts stats by their descriptions and not their names. The following stat descriptions insert an extra
    # space before the single digit numbers (2, 4, 8) so stats will be sorted numerically (2, 4, 8, 16, 32) instead of
    # alphabetically (16, 2, 32, 4, 8).
    CompressStat('compress_read_ratio_hist_2', 'pages read from disk with compression ratio smaller than  2'),
    CompressStat('compress_read_ratio_hist_4', 'pages read from disk with compression ratio smaller than  4'),
    CompressStat('compress_read_ratio_hist_8', 'pages read from disk with compression ratio smaller than  8'),
    CompressStat('compress_read_ratio_hist_16', 'pages read from disk with compression ratio smaller than 16'),
    CompressStat('compress_read_ratio_hist_32', 'pages read from disk with compression ratio smaller than 32'),
    CompressStat('compress_read_ratio_hist_64', 'pages read from disk with compression ratio smaller than 64'),
    CompressStat('compress_read_ratio_hist_max', 'pages read from disk with compression ratio greater than 64'),
    CompressStat('compress_write', 'pages written to disk'),
    CompressStat('compress_write_fail', 'page written to disk failed to compress'),
    CompressStat('compress_write_ratio_hist_2', 'pages written to disk with compression ratio smaller than  2'),
    CompressStat('compress_write_ratio_hist_4', 'pages written to disk with compression ratio smaller than  4'),
    CompressStat('compress_write_ratio_hist_8', 'pages written to disk with compression ratio smaller than  8'),
    CompressStat('compress_write_ratio_hist_16', 'pages written to disk with compression ratio smaller than 16'),
    CompressStat('compress_write_ratio_hist_32', 'pages written to disk with compression ratio smaller than 32'),
    CompressStat('compress_write_ratio_hist_64', 'pages written to disk with compression ratio smaller than 64'),
    CompressStat('compress_write_ratio_hist_max', 'pages written to disk with compression ratio greater than 64'),
    CompressStat('compress_write_too_small', 'page written to disk was too small to compress'),

    ##########################################
    # Cursor operations
    ##########################################
    CursorStat('cursor_cache', 'close calls that result in cache'),
    CursorStat('cursor_create', 'create calls'),
    CursorStat('cursor_insert', 'insert calls'),
    CursorStat('cursor_insert_bulk', 'bulk loaded cursor insert calls'),
    CursorStat('cursor_insert_bytes', 'insert key and value bytes', 'size'),
    CursorStat('cursor_modify', 'modify'),
    CursorStat('cursor_modify_bytes', 'modify key and value bytes affected', 'size'),
    CursorStat('cursor_modify_bytes_touch', 'modify value bytes modified', 'size'),
    CursorStat('cursor_next', 'next calls'),
    CursorStat('cursor_next_raw_kv_batch', 'cursor next raw key value batch calls'),
    CursorStat('cursor_next_raw_kv_batch_allocations', 'number of memory allocations performed in service of cursor next raw key value batch'),
    CursorStat('cursor_next_raw_kv_batch_requested', 'number of results requested by callers of cursor next raw key value batch'),
    CursorStat('cursor_next_raw_kv_batch_result', 'number of results returned by cursor next raw key value batch'),
    CursorStat('cursor_prev', 'prev calls'),
    CursorStat('cursor_remove', 'remove calls'),
    CursorStat('cursor_remove_bytes', 'remove key bytes removed', 'size'),
    CursorStat('cursor_reopen', 'cache cursors reuse count'),
    CursorStat('cursor_reserve', 'reserve calls'),
    CursorStat('cursor_reset', 'reset calls'),
    CursorStat('cursor_restart', 'operation restarted'),
    CursorStat('cursor_search', 'search calls'),
    CursorStat('cursor_search_hs', 'search history store calls'),
    CursorStat('cursor_search_near', 'search near calls'),
    CursorStat('cursor_truncate', 'truncate calls'),
    CursorStat('cursor_update', 'update calls'),
    CursorStat('cursor_update_bytes', 'update key and value bytes', 'size'),
    CursorStat('cursor_update_bytes_changed', 'update value size change', 'size'),
    CursorStat('cursor_write_exceeds_disagg_page_limit', 'writes rejected for exceeding the maximum disaggregated page size'),

    ##########################################
    # Reconciliation statistics
    ##########################################
    RecStat('rec_dictionary', 'dictionary matches'),
    RecStat('rec_multiblock_max', 'maximum blocks required for a page', 'max_aggregate,no_scale'),
    RecStat('rec_prefix_compression_delta', 'leaf delta page key bytes discarded using prefix compression', 'size'),
    RecStat('rec_prefix_compression_full', 'leaf full page key bytes discarded using prefix compression', 'size'),
    RecStat('rec_suffix_compression', 'internal page key bytes discarded using suffix compression', 'size'),

    ##########################################
    # Session operations
    ##########################################
    SessionOpStat('session_compact', 'object compaction'),
]

##########################################
# CONNECTION AND DATA SOURCE statistics
##########################################
conn_dsrc_stats = [
    ##########################################
    # Autocommit statistics
    ##########################################
    AutoCommitStat('autocommit_readonly_retry', 'retries for readonly operations'),
    AutoCommitStat('autocommit_update_retry', 'retries for update operations'),

    ##########################################
    # Backup statistics
    ##########################################
    BackupStat('backup_blocks_compressed', 'total modified incremental blocks with compressed data'),
    BackupStat('backup_blocks_uncompressed', 'total modified incremental blocks without compressed data'),

    ##########################################
    # Cache and eviction statistics
    ##########################################
    CacheStat('cache_bytes_dirty', 'tracked dirty bytes in the cache', 'no_clear,no_scale,size', otel_type='otel_gauge'),
    CacheStat('cache_bytes_dirty_internal', 'tracked dirty internal page bytes in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_dirty_leaf', 'tracked dirty leaf page bytes in the cache', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_dirty_total', 'bytes dirty in the cache cumulative', 'no_clear,no_scale,size'),
    CacheStat('cache_bytes_inuse', 'bytes currently in the cache', 'no_clear,no_scale,size', otel_type='otel_gauge'),
    CacheStat('cache_bytes_read', 'bytes read into cache', 'size', otel_type='otel_counter'),
    CacheStat('cache_bytes_write', 'bytes written from cache', 'size', otel_type='otel_counter'),
    CacheStat('cache_cas_btree_max_lsn_race', 'number of times when cas update the btree max_lsn failed'),
    CacheStat('cache_evict_split_failed_lock', 'realizing in-memory split after reconciliation failed due to internal lock busy'),
    CacheStat('cache_eviction_ahead_of_last_materialized_lsn', 'pages evicted ahead of the page materialization frontier'),
    CacheStat('cache_eviction_app_threads_fill_ratio_25_50', 'application threads eviction requested with cache fill ratio >= 25% and < 50%'),
    CacheStat('cache_eviction_app_threads_fill_ratio_50_75', 'application threads eviction requested with cache fill ratio >= 50% and < 75%'),
    CacheStat('cache_eviction_app_threads_fill_ratio_gt_75', 'application threads eviction requested with cache fill ratio >= 75%'),
    CacheStat('cache_eviction_app_threads_fill_ratio_lt_25', 'application threads eviction requested with cache fill ratio < 25%'),
    CacheStat('cache_eviction_app_threads_skip_updates_dirty_page', 'application threads eviction skip page with updates or dirty page'),
    CacheStat('cache_eviction_blocked_checkpoint', 'checkpoint blocked page eviction'),
    CacheStat('cache_eviction_blocked_checkpoint_hs', 'checkpoint of history store file blocked non-history store page eviction'),
    CacheStat('cache_eviction_blocked_disagg_dirty_internal_page', 'dirty internal page cannot be evicted in disaggregated storage'),
    CacheStat('cache_eviction_blocked_disagg_next_checkpoint', 'page eviction blocked in disaggregated storage as it can only be written by the next checkpoint'),
    CacheStat('cache_eviction_blocked_hazard', 'hazard pointer blocked page eviction'),
    CacheStat('cache_eviction_blocked_internal_page_split', 'internal page split blocked its eviction'),
    CacheStat('cache_eviction_blocked_materialization', 'page eviction blocked due to materialization frontier'),
    CacheStat('cache_eviction_blocked_multi_block_reconciliation_during_checkpoint', 'multi-block reconciliation blocked whilst checkpoint is running'),
    CacheStat('cache_eviction_blocked_no_progress', 'eviction gave up due to no progress being made'),
    CacheStat('cache_eviction_blocked_no_ts_checkpoint_race_1', 'eviction gave up due to detecting a disk value without a timestamp behind the last update on the chain'),
    CacheStat('cache_eviction_blocked_no_ts_checkpoint_race_2', 'eviction gave up due to detecting a tombstone without a timestamp ahead of the selected on disk update'),
    CacheStat('cache_eviction_blocked_no_ts_checkpoint_race_3', 'eviction gave up due to detecting a tombstone without a timestamp ahead of the selected on disk update after validating the update chain'),
    CacheStat('cache_eviction_blocked_no_ts_checkpoint_race_4', 'eviction gave up due to detecting update chain entries without timestamps after the selected on disk update'),
    CacheStat('cache_eviction_blocked_overflow_keys', 'overflow keys on a multiblock row-store page blocked its eviction'),
    CacheStat('cache_eviction_blocked_precise_checkpoint', 'precise checkpoint caused an eviction to be skipped because any dirty content needs to remain in cache'),
    CacheStat('cache_eviction_blocked_prefetched', 'eviction server skipped the pages when prefetching'),
    CacheStat('cache_eviction_blocked_prune_timestamp', 'garbage collection from the ingest btree page is skipped because the prune timestamp has not moved'),
    CacheStat('cache_eviction_blocked_recently_modified', 'recent modification of a page blocked its eviction'),
    CacheStat('cache_eviction_blocked_remove_hs_race_with_checkpoint', 'eviction gave up due to needing to remove a record from the history store but checkpoint is running'),
    CacheStat('cache_eviction_blocked_uncommitted_truncate', 'uncommitted truncate blocked page eviction'),
    CacheStat('cache_eviction_clean', 'unmodified pages evicted'),
    CacheStat('cache_eviction_deepen', 'page split during eviction deepened the tree'),
    CacheStat('cache_eviction_dirty', 'modified pages evicted'),
    CacheStat('cache_eviction_dirty_obsolete_tw', 'pages dirtied due to obsolete time window by eviction'),
    CacheStat('cache_eviction_hs_cursor_not_cached', 'history store cursor not cached during eviction'),
    CacheStat('cache_eviction_hs_shared_cursor_not_cached', 'shared history store cursor not cached during eviction'),
    CacheStat('cache_eviction_internal', 'internal pages evicted'),
    CacheStat('cache_eviction_multiblock_checkpoint_flagged', 'pages with an unresolved multiblock split flagged by checkpoint to be evicted soon'),
    CacheStat('cache_eviction_multiblock_split_re_reconciled', 'pages with an unresolved multiblock split re-reconciled by checkpoint'),
    CacheStat('cache_eviction_pages_queued_clean', 'eviction walk pages queued that were clean'),
    CacheStat('cache_eviction_pages_queued_dirty', 'eviction walk pages queued that were dirty'),
    CacheStat('cache_eviction_pages_queued_updates', 'eviction walk pages queued that had updates'),
    CacheStat('cache_eviction_pages_seen', 'pages seen by eviction walk'),
    CacheStat('cache_eviction_pages_seen_clean', 'eviction walk pages seen that were clean'),
    CacheStat('cache_eviction_pages_seen_dirty', 'eviction walk pages seen that were dirty'),
    CacheStat('cache_eviction_pages_seen_updates', 'eviction walk pages seen that had updates'),
    CacheStat('cache_eviction_random_sample_inmem_root', 'locate a random in-mem ref by examining all entries on the root page'),
    CacheStat('cache_eviction_split_internal', 'internal pages split during eviction'),
    CacheStat('cache_eviction_split_leaf', 'leaf pages split during eviction'),
    CacheStat('cache_eviction_target_page_ge128', 'eviction walk target pages histogram - 128 and higher'),
    CacheStat('cache_eviction_target_page_lt10', 'eviction walk target pages histogram - 0-9'),
    CacheStat('cache_eviction_target_page_lt128', 'eviction walk target pages histogram - 64-128'),
    CacheStat('cache_eviction_target_page_lt32', 'eviction walk target pages histogram - 10-31'),
    CacheStat('cache_eviction_target_page_lt64', 'eviction walk target pages histogram - 32-63'),
    CacheStat('cache_eviction_target_page_reduced', 'eviction walk target pages reduced due to history store cache pressure'),
    CacheStat('cache_eviction_trigger_dirty_reached', 'number of times dirty trigger was reached'),
    CacheStat('cache_eviction_trigger_reached', 'number of times eviction trigger was reached'),
    CacheStat('cache_eviction_trigger_updates_reached', 'number of times updates trigger was reached'),
    CacheStat('cache_hs_btree_truncate', 'history store table truncation to remove all the keys of a btree'),
    CacheStat('cache_hs_btree_truncate_dryrun', 'history store table truncations that would have happened in non-dryrun mode'),
    CacheStat('cache_hs_insert', 'history store table insert calls'),
    CacheStat('cache_hs_insert_full_update', 'the number of times full update inserted to history store'),
    CacheStat('cache_hs_insert_restart', 'history store table insert calls that returned restart'),
    CacheStat('cache_hs_insert_reverse_modify', 'the number of times reverse modify inserted to history store'),
    CacheStat('cache_hs_key_processed', 'history store table key to be processed'),
    CacheStat('cache_hs_key_truncate', 'history store table truncation to remove an update'),
    CacheStat('cache_hs_key_truncate_onpage_removal', 'history store table truncation to remove range of updates due to key being removed from the data page during reconciliation'),
    CacheStat('cache_hs_key_truncate_rts', 'history store table truncation by rollback to stable to remove an update'),
    CacheStat('cache_hs_key_truncate_rts_dryrun', 'history store table truncations to remove an update that would have happened in non-dryrun mode'),
    CacheStat('cache_hs_key_truncate_rts_unstable', 'history store table truncation by rollback to stable to remove an unstable update'),
    CacheStat('cache_hs_key_truncate_rts_unstable_dryrun', 'history store table truncations to remove an unstable update that would have happened in non-dryrun mode'),
    CacheStat('cache_hs_order_lose_durable_timestamp', 'history store table resolved updates without timestamps that lose their durable timestamp'),
    CacheStat('cache_hs_order_reinsert', 'history store table updates without timestamps fixed up by reinserting with the fixed timestamp'),
    CacheStat('cache_hs_order_remove', 'history store table truncation to remove range of updates due to an update without a timestamp on data page'),
    CacheStat('cache_hs_read', 'history store table reads'),
    CacheStat('cache_hs_read_miss', 'history store table reads missed'),
    CacheStat('cache_hs_read_squash', 'history store table reads requiring squashed modifies'),
    CacheStat('cache_hs_update_processed', 'history store table update to be processed'),
    CacheStat('cache_hs_write_squash', 'history store table writes requiring squashed modifies'),
    CacheStat('cache_inmem_split', 'in-memory page splits'),
    CacheStat('cache_inmem_split_ingest', 'in-memory page splits performed on ingest btree pages'),
    CacheStat('cache_inmem_splittable', 'in-memory page passed criteria to be split'),
    CacheStat('cache_obsolete_updates_removed', 'obsolete updates removed'),
    CacheStat('cache_pages_prefetch', 'pages requested from the cache due to pre-fetch'),
    CacheStat('cache_pages_requested', 'pages requested from the cache', otel_type='otel_counter'),
    CacheStat('cache_pages_requested_hs', 'pages requested from the history store'),
    CacheStat('cache_pages_requested_internal', 'pages requested from the cache internal'),
    CacheStat('cache_pages_requested_leaf', 'pages requested from the cache leaf'),
    CacheStat('cache_read', 'pages read into cache', otel_type='otel_counter'),
    CacheStat('cache_read_checkpoint', 'pages read into cache by checkpoint'),
    CacheStat('cache_read_deleted', 'pages read into cache after truncate'),
    CacheStat('cache_read_deleted_prepared', 'pages read into cache after truncate in prepare state'),
    CacheStat('cache_read_delta_updates', 'size of delta updates reconstructed on the base page'),
    CacheStat('cache_read_internal', 'internal pages read into cache'),
    CacheStat('cache_read_internal_delta', 'number of internal pages read that had deltas attached'),
    CacheStat('cache_read_leaf', 'leaf pages read into cache'),
    CacheStat('cache_read_leaf_delta', 'number of leaf pages read that had deltas attached'),
    CacheStat('cache_read_overflow', 'overflow pages read into cache'),
    CacheStat('cache_read_restored_tombstone_bytes', 'size of tombstones restored when reading a page'),
    CacheStat('cache_read_trimmed', 'pages read into cache whose read buffer was trimmed to the page size'),
    CacheStat('cache_read_trimmed_bytes', 'bytes released by trimming page read buffers', 'size'),
    CacheStat('cache_reverse_splits', 'reverse splits performed'),
    CacheStat('cache_reverse_splits_skipped_vlcs', 'reverse splits skipped because of VLCS namespace gap restrictions'),
    CacheStat('cache_scrub_restore', 'reconciled pages scrubbed and added back to the cache clean'),
    CacheStat('cache_write', 'pages written from cache'),
    CacheStat('cache_write_hs', 'page written requiring history store records'),
    CacheStat('cache_write_restore_invisible', 'pages written requiring in-memory restoration due to invisible updates'),
    CacheStat('cache_write_restore_scrub', 'pages written requiring in-memory restoration due to scrub eviction'),
    CacheStat('cache_write_restore_scrub_checkpoint', 'pages written requiring in-memory restoration due to checkpoint scrub'),
    CacheStat('cache_write_restore_scrub_skipped_dirty', 'checkpoint scrub skipped because the page will be left dirty'),

    ##########################################
    # Checkpoint Cleanup statistics
    ##########################################
    CheckpointCleanupStat('checkpoint_cleanup_pages_deleted_not_visible_all', 'internal pages whose deleted children were all still visible to some reader'),
    CheckpointCleanupStat('checkpoint_cleanup_pages_evict', 'pages added for eviction'),
    CheckpointCleanupStat('checkpoint_cleanup_pages_obsolete_tw', 'pages dirtied due to obsolete time window'),
    CheckpointCleanupStat('checkpoint_cleanup_pages_read_obsolete_tw', 'pages read into cache due to obsolete time window'),
    CheckpointCleanupStat('checkpoint_cleanup_pages_read_reclaim_space', 'pages read into cache (reclaim_space)'),
    CheckpointCleanupStat('checkpoint_cleanup_pages_removed', 'pages removed'),
    CheckpointCleanupStat('checkpoint_cleanup_pages_visited', 'pages visited'),
    CheckpointCleanupStat('checkpoint_cleanup_pages_walk_skipped', 'pages skipped during tree walk'),

    ##########################################
    # Checkpoint statistics
    ##########################################
    CheckpointStat('checkpoint_snapshot_acquired', 'checkpoint has acquired a snapshot for its transaction'),

    ##########################################
    # Cursor operations
    ##########################################
    CursorStat('cursor_bounds_comparisons', 'cursor bounds comparisons performed'),
    CursorStat('cursor_bounds_next_early_exit', 'cursor bounds next early exit'),
    CursorStat('cursor_bounds_next_unpositioned', 'cursor bounds next called on an unpositioned cursor'),
    CursorStat('cursor_bounds_prev_early_exit', 'cursor bounds prev early exit'),
    CursorStat('cursor_bounds_prev_unpositioned', 'cursor bounds prev called on an unpositioned cursor'),
    CursorStat('cursor_bounds_reset', 'cursor bounds cleared from reset'),
    CursorStat('cursor_bounds_search_early_exit', 'cursor bounds search early exit'),
    CursorStat('cursor_bounds_search_near_repositioned_cursor', 'cursor bounds search near call repositioned cursor'),
    CursorStat('cursor_next_hs_tombstone', 'cursor next calls that skip due to a globally visible history store tombstone'),
    CursorStat('cursor_next_skip_ge_100', 'cursor next calls that skip greater than or equal to 100 entries'),
    CursorStat('cursor_next_skip_lt_100', 'cursor next calls that skip greater than 1 and fewer than 100 entries'),
    CursorStat('cursor_next_skip_total', 'Total number of entries skipped by cursor next calls'),
    CursorStat('cursor_open_count', 'open cursor count', 'no_clear,no_scale'),
    CursorStat('cursor_open_time_internal_usecs', 'open cursor time internal (usecs)', 'no_clear,no_scale'),
    CursorStat('cursor_open_time_user_usecs', 'open cursor time application (usecs)', 'no_clear,no_scale'),
    CursorStat('cursor_prev_hs_tombstone', 'cursor prev calls that skip due to a globally visible history store tombstone'),
    CursorStat('cursor_prev_skip_ge_100', 'cursor prev calls that skip greater than or equal to 100 entries'),
    CursorStat('cursor_prev_skip_lt_100', 'cursor prev calls that skip less than 100 entries'),
    CursorStat('cursor_prev_skip_total', 'Total number of entries skipped by cursor prev calls'),
    CursorStat('cursor_reposition', 'Total number of times cursor temporarily releases pinned page to encourage eviction of hot or large page'),
    CursorStat('cursor_reposition_failed', 'Total number of times cursor fails to temporarily release pinned page to encourage eviction of hot or large page'),
    CursorStat('cursor_search_near_prefix_fast_paths', 'Total number of times a search near has exited due to prefix config'),
    CursorStat('cursor_skip_hs_cur_position', 'Total number of entries skipped to position the history store cursor'),
    CursorStat('cursor_tree_walk_del_leaf_page_skip', 'Total number of deleted leaf pages skipped during tree walk'),
    CursorStat('cursor_tree_walk_inmem_del_page_skip', 'Total number of in-memory deleted pages skipped during tree walk'),
    CursorStat('cursor_tree_walk_ondisk_del_internal_page_skip', 'Total number of on-disk deleted internal pages skipped during tree walk'),
    CursorStat('cursor_tree_walk_ondisk_del_page_skip', 'Total number of on-disk deleted pages skipped during tree walk'),
    CursorStat('cursor_tree_walk_read_only_del_internal_page_skip', 'Total number of in-memory deleted internal pages of a read-only btree skipped during tree walk'),
    CursorStat('cursor_tree_walk_skip_lock_contended', 'Total number of times a tree walk waited for the page lock during the page skip check'),
    CursorStat('cursor_truncate_fast_delete_fallback_in_memory', 'range truncate fast-delete candidates in memory or busy'),
    CursorStat('cursor_truncate_fast_delete_fallback_pages', 'range truncate fast-delete candidates rejected'),
    CursorStat('cursor_truncate_fast_delete_pages', 'range truncate fast-delete pages'),
    CursorStat('cursor_truncate_fast_delete_pages_skipped_already_deleted', 'range truncate fast-delete skipped, all entries already deleted'),
    CursorStat('cursor_truncate_internal_bytes_dirtied', 'range truncate internal page bytes newly dirtied', 'size'),
    CursorStat('cursor_truncate_internal_pages_dirtied', 'range truncate internal pages newly dirtied'),

    ##########################################
    # Cursor API error statistics
    ##########################################
    CursorErrorStat('cursor_bound_error', 'cursor bound calls that return an error'),
    CursorErrorStat('cursor_cache_error', 'cursor cache calls that return an error'),
    CursorErrorStat('cursor_close_error', 'cursor close calls that return an error'),
    CursorErrorStat('cursor_compare_error', 'cursor compare calls that return an error'),
    CursorErrorStat('cursor_equals_error', 'cursor equals calls that return an error'),
    CursorErrorStat('cursor_get_key_error', 'cursor get key calls that return an error'),
    CursorErrorStat('cursor_get_value_error', 'cursor get value calls that return an error'),
    CursorErrorStat('cursor_insert_error', 'cursor insert calls that return an error'),
    CursorErrorStat('cursor_largest_key_error', 'cursor largest key calls that return an error'),
    CursorErrorStat('cursor_modify_error', 'cursor modify calls that return an error'),
    CursorErrorStat('cursor_next_error', 'cursor next calls that return an error'),
    CursorErrorStat('cursor_next_random_error', 'cursor next random calls that return an error'),
    CursorErrorStat('cursor_next_raw_kv_batch_error', 'cursor next raw kv batch calls that return an error'),
    CursorErrorStat('cursor_prev_error', 'cursor prev calls that return an error'),
    CursorErrorStat('cursor_reconfigure_error', 'cursor reconfigure calls that return an error'),
    CursorErrorStat('cursor_remove_error', 'cursor remove calls that return an error'),
    CursorErrorStat('cursor_reopen_error', 'cursor reopen calls that return an error'),
    CursorErrorStat('cursor_reserve_error', 'cursor reserve calls that return an error'),
    CursorErrorStat('cursor_reset_error', 'cursor reset calls that return an error'),
    CursorErrorStat('cursor_search_error', 'cursor search calls that return an error'),
    CursorErrorStat('cursor_search_near_error', 'cursor search near calls that return an error'),
    CursorErrorStat('cursor_update_error', 'cursor update calls that return an error'),

    ##########################################
    # Disaggregated block manager statistics
    ##########################################
    BlockDisaggStat('disagg_block_get', 'Disaggregated block manager get'),
    BlockDisaggStat('disagg_block_get_cold', 'Disaggregated block manager get cold page'),
    BlockDisaggStat('disagg_block_hs_byte_read', 'Bytes read from the shared history store in SLS', 'size'),
    BlockDisaggStat('disagg_block_hs_byte_write', 'Bytes written to the shared history store in SLS', 'size'),
    BlockDisaggStat('disagg_block_hs_get', 'Disaggregated block manager get from the shared history store in SLS'),
    BlockDisaggStat('disagg_block_hs_put', 'Disaggregated block manager put to the shared history store in SLS'),
    BlockDisaggStat('disagg_block_page_discard', 'Disaggregated block manager page discard calls'),
    BlockDisaggStat('disagg_block_plh_put_failed', 'Disaggregated block manager log handle put failure'),
    BlockDisaggStat('disagg_block_put', 'Disaggregated block manager put'),
    BlockDisaggStat('disagg_block_put_cold', 'Disaggregated block manager put cold page'),
    BlockDisaggStat('disagg_block_read_ahead_frontier', 'Disaggregated block manager read ahead of materialization frontier'),

    ##########################################
    # Layered table statistics
    ##########################################
    LayeredStat('layered_curs_blind_remove_follower', 'cursor blind remove operations on a follower', otel_type='otel_counter'),
    LayeredStat('layered_curs_blind_remove_ingest_deleted', 'cursor blind remove operations on a key already removed locally', otel_type='otel_counter'),
    LayeredStat('layered_curs_insert', 'Layered table cursor insert operations'),
    LayeredStat('layered_curs_modify', 'Layered table cursor modify operations'),
    LayeredStat('layered_curs_next', 'Layered table cursor next operations'),
    LayeredStat('layered_curs_next_ingest', 'Layered table cursor next operations from the ingest btrees'),
    LayeredStat('layered_curs_next_stable', 'Layered table cursor next operations from the stable btrees'),
    LayeredStat('layered_curs_open_stable', 'Layered table cursor opens the stable btree for the first time'),
    LayeredStat('layered_curs_open_stable_ckpt_pickup_race', 'Layered table cursor stable open raced a checkpoint pickup'),
    LayeredStat('layered_curs_open_stable_refused', 'Layered table cursor stable open refused to preserve a transaction snapshot'),
    LayeredStat('layered_curs_open_stable_stepdown_race', 'Layered table cursor stable open retried after racing a step-down'),
    LayeredStat('layered_curs_prev', 'Layered table cursor prev operations'),
    LayeredStat('layered_curs_prev_ingest', 'Layered table cursor prev operations from the ingest btrees'),
    LayeredStat('layered_curs_prev_stable', 'Layered table cursor prev operations from the stable btrees'),
    LayeredStat('layered_curs_remove', 'Layered table cursor remove operations'),
    LayeredStat('layered_curs_reopen_stable', 'Layered table cursor reopens the stable btree (role change or checkpoint advance)'),
    LayeredStat('layered_curs_restore_walk', 'Layered table cursor walk restoration attempts after prepare conflicts'),
    LayeredStat('layered_curs_search', 'Layered table cursor search operations'),
    LayeredStat('layered_curs_search_ingest', 'Layered table cursor search operations from the ingest btrees'),
    LayeredStat('layered_curs_search_near', 'Layered table cursor search near operations'),
    LayeredStat('layered_curs_search_near_ingest', 'Layered table cursor search near operations from the ingest btrees'),
    LayeredStat('layered_curs_search_near_stable', 'Layered table cursor search near operations from the stable btrees'),
    LayeredStat('layered_curs_search_stable', 'Layered table cursor search operations from the stable btrees'),
    LayeredStat('layered_curs_stable_value_tombstone', 'Layered table stable values equal to the tombstone byte sequence'),
    LayeredStat('layered_curs_stable_value_tombstone_prefix', 'Layered table stable values beginning with the tombstone byte sequence and ending with a non-tombstone byte'),
    LayeredStat('layered_curs_stable_value_tombstone_suffix', 'Layered table stable values beginning with the tombstone byte sequence and ending with a tombstone byte'),
    LayeredStat('layered_curs_stable_value_tombstone_x3', 'Layered table stable values equal to three tombstone bytes'),
    LayeredStat('layered_curs_update', 'Layered table cursor update operations'),
    LayeredStat('layered_stable_live_open_refused', 'Layered table live stable open refused on a follower'),

    LayeredStat('layered_table_manager_checkpoints', 'checkpoints performed on this table by the layered table manager'),
    LayeredStat('layered_table_manager_checkpoints_disagg_pick_up_failed', 'disagg pick up checkpoints failed'),
    LayeredStat('layered_table_manager_checkpoints_disagg_pick_up_succeed', 'disagg pick up checkpoints succeeded'),
    LayeredStat('layered_table_manager_logops_applied', 'how many log applications the layered table manager applied on this tree'),
    LayeredStat('layered_table_manager_logops_skipped', 'how many log applications the layered table manager skipped on this tree'),
    LayeredStat('layered_table_manager_skip_lsn', 'how many previously-applied LSNs the layered table manager skipped on this tree'),

    LayeredStat('layered_truncate_ingest_tombstones_written', 'follower truncate ingest tombstones written'),
    LayeredStat('layered_truncate_list_clear_entries_removed', 'truncate list entries removed by clearing'),
    LayeredStat('layered_truncate_list_entries_inserted', 'truncate list entries inserted'),
    LayeredStat('layered_truncate_list_gc_entries_examined', 'truncate list entries examined by garbage collection'),
    LayeredStat('layered_truncate_list_gc_entries_removed', 'the number of truncate list entries removed by garbage collection'),
    LayeredStat('layered_truncate_list_gc_runs', 'the number of times truncate list garbage collection ran with a valid prune timestamp'),
    LayeredStat('layered_truncate_list_rollback_entries_removed', 'truncate list entries removed by transaction rollback'),
    LayeredStat('layered_truncate_list_search_calls', 'the number of times the truncate list was searched'),
    LayeredStat('layered_truncate_list_search_entries_walked', 'the number of truncate list entries walked during search'),
    LayeredStat('layered_truncate_list_search_hits', 'truncate list searches that completed with a matching range'),
    LayeredStat('layered_truncate_list_search_misses', 'truncate list searches that completed without a matching range'),
    LayeredStat('layered_truncate_list_write_conflicts', 'truncate list write conflicts'),

    ##########################################
    # Reconciliation statistics
    ##########################################
    RecStat('rec_average_internal_page_delta_chain_length', 'average length of delta chain on internal page with deltas'),
    RecStat('rec_average_leaf_page_delta_chain_length', 'average length of delta chain on leaf page with deltas'),
    RecStat('rec_deleted_ref_discarded', 'deleted child references discarded'),
    RecStat('rec_free_page_id_due_to_failed_replacement_reconciliation', 'free page ID due to failed page replacement reconciliation in disagg'),
    RecStat('rec_hs_wrapup_next_prev_calls', 'cursor next/prev calls during HS wrapup search_near'),
    RecStat('rec_ingest_garbage_collection_keys_disk_image', 'number of keys that are garbage collected from the disk images in the ingest btrees for disaggregated storage'),
    RecStat('rec_ingest_garbage_collection_keys_update_chain', 'number of keys that are garbage collected from the update chains in the ingest btrees for disaggregated storage'),
    RecStat('rec_ingest_keep_prepare_rollback', 'ingest btree reconciliation keeps the aborted prepare updates'),
    RecStat('rec_max_internal_page_deltas', 'max deltas seen on internal page during reconciliation'),
    RecStat('rec_max_leaf_page_deltas', 'max deltas seen on leaf page during reconciliation'),
    RecStat('rec_multiblock_internal', 'internal page multi-block writes'),
    RecStat('rec_multiblock_leaf', 'leaf page multi-block writes'),
    RecStat('rec_overflow_key_leaf', 'leaf-page overflow keys'),
    RecStat('rec_overflow_value', 'overflow values written'),
    RecStat('rec_page_delete', 'pages deleted'),
    RecStat('rec_page_delta_eligible', 'pages eligible for delta generation'),
    RecStat('rec_page_delta_internal', 'internal page deltas written'),
    RecStat('rec_page_delta_internal_key_deleted', 'internal page delta keys deleted'),
    RecStat('rec_page_delta_internal_key_updated', 'internal page delta keys updated/inserted'),
    RecStat('rec_page_delta_leaf', 'leaf page deltas written'),
    RecStat('rec_page_delta_rejected_build_failed', 'page deltas rejected: build function returned false (disabled, in-memory split, or internal page constraints not met)'),
    RecStat('rec_page_delta_rejected_chain_size', 'page deltas rejected because the delta chain would be larger than the maximum disaggregated write size'),
    RecStat('rec_page_delta_rejected_delete_threshold', 'page deltas rejected due to too many keys removed from the disk image'),
    RecStat('rec_page_delta_rejected_invalid_page_id', 'page deltas rejected due to invalid page ID'),
    RecStat('rec_page_delta_rejected_max_consecutive_exceeded', 'page deltas rejected due to max consecutive limit'),
    RecStat('rec_page_delta_rejected_multiblock', 'page deltas rejected due to multiblock reconciliation'),
    RecStat('rec_page_delta_rejected_non_single_page', 'page deltas rejected due to non-single page in previous reconciliation'),
    RecStat('rec_page_delta_rejected_size_threshold', 'page deltas rejected due to size threshold'),
    RecStat('rec_page_delta_rejected_zero_entries', 'page deltas rejected due to zero entries'),
    RecStat('rec_page_delta_shared_hs_internal', 'internal page deltas written for the shared history store'),
    RecStat('rec_page_delta_shared_hs_leaf', 'leaf page deltas written for the shared history store'),
    RecStat('rec_page_full_image_internal', 'full internal pages written instead of a page delta'),
    RecStat('rec_page_full_image_leaf', 'full leaf pages written instead of a page delta'),
    RecStat('rec_page_full_image_shared_hs_internal', 'full internal pages written instead of a page delta for the shared history store'),
    RecStat('rec_page_full_image_shared_hs_leaf', 'full leaf pages written instead of a page delta for the shared history store'),
    RecStat('rec_page_mods_gt500', 'changes since prior reconciliation (bucket 8) greater than 500'),
    RecStat('rec_page_mods_le10', 'changes since prior reconciliation (bucket 2) between 6 and 10'),
    RecStat('rec_page_mods_le100', 'changes since prior reconciliation (bucket 5) between 51 and 100'),
    RecStat('rec_page_mods_le20', 'changes since prior reconciliation (bucket 3) between 11 and 20'),
    RecStat('rec_page_mods_le200', 'changes since prior reconciliation (bucket 6) between 101 and 200'),
    RecStat('rec_page_mods_le5', 'changes since prior reconciliation (bucket 1) between 1 and 5'),
    RecStat('rec_page_mods_le50', 'changes since prior reconciliation (bucket 4) between 21 and 50'),
    RecStat('rec_page_mods_le500', 'changes since prior reconciliation (bucket 7) between 201 and 500'),
    RecStat('rec_pages', 'page reconciliation calls'),
    RecStat('rec_pages_eviction', 'page reconciliation calls for eviction'),
    RecStat('rec_pages_size_100MB_to_1GB', 'page reconciliation calls for pages between 100MB and 1GB'),
    RecStat('rec_pages_size_10MB_to_100MB', 'page reconciliation calls for pages between 10 and 100MB'),
    RecStat('rec_pages_size_1GB_plus', 'page reconciliation calls for pages over 1GB'),
    RecStat('rec_pages_size_1MB_to_10MB', 'page reconciliation calls for pages between 1 and 10MB'),
    RecStat('rec_pages_with_internal_deltas', 'pages written with at least one internal page delta'),
    RecStat('rec_pages_with_leaf_deltas', 'pages written with at least one leaf page delta'),
    RecStat('rec_skip_write', 'writes skipped in disaggregated storage'),
    RecStat('rec_time_aggr_newest_start_durable_ts', 'pages written including an aggregated newest start durable timestamp'),
    RecStat('rec_time_aggr_newest_stop_durable_ts', 'pages written including an aggregated newest stop durable timestamp'),
    RecStat('rec_time_aggr_newest_stop_ts', 'pages written including an aggregated newest stop timestamp'),
    RecStat('rec_time_aggr_newest_stop_txn', 'pages written including an aggregated newest stop transaction ID'),
    RecStat('rec_time_aggr_newest_txn', 'pages written including an aggregated newest transaction ID'),
    RecStat('rec_time_aggr_oldest_start_ts', 'pages written including an aggregated oldest start timestamp'),
    RecStat('rec_time_aggr_prepared', 'pages written including an aggregated prepare'),
    RecStat('rec_time_window_bytes_ts', 'approximate byte size of timestamps in pages written'),
    RecStat('rec_time_window_bytes_txn', 'approximate byte size of transaction IDs in pages written'),
    RecStat('rec_time_window_durable_start_ts', 'records written including a start durable timestamp'),
    RecStat('rec_time_window_durable_stop_ts', 'records written including a stop durable timestamp'),
    RecStat('rec_time_window_pages_durable_start_ts', 'pages written including at least one start durable timestamp'),
    RecStat('rec_time_window_pages_durable_stop_ts', 'pages written including at least one stop durable timestamp'),
    RecStat('rec_time_window_pages_prepared', 'pages written including at least one prepare state'),
    RecStat('rec_time_window_pages_start_ts', 'pages written including at least one start timestamp'),
    RecStat('rec_time_window_pages_start_txn', 'pages written including at least one start transaction ID'),
    RecStat('rec_time_window_pages_stop_ts', 'pages written including at least one stop timestamp'),
    RecStat('rec_time_window_pages_stop_txn', 'pages written including at least one stop transaction ID'),
    RecStat('rec_time_window_prepared', 'records written including a prepare state'),
    RecStat('rec_time_window_start_ts', 'records written including a start timestamp'),
    RecStat('rec_time_window_start_txn', 'records written including a start transaction ID'),
    RecStat('rec_time_window_stop_ts', 'records written including a stop timestamp'),
    RecStat('rec_time_window_stop_txn', 'records written including a stop transaction ID'),
    RecStat('rec_vlcs_emptied_pages', 'VLCS pages explicitly reconciled as empty'),

    ##########################################
    # Transaction statistics
    ##########################################
    TxnStat('txn_read_overflow_remove', 'number of times overflow removed value is read'),
    TxnStat('txn_read_race_prepare_commit', 'a reader raced with a prepared transaction commit and skipped an update or updates'),
    TxnStat('txn_read_race_prepare_update', 'race to read prepared update retry'),
    TxnStat('txn_rts_btrees_applied', 'rollback to stable applied btrees'),
    TxnStat('txn_rts_btrees_skipped', 'rollback to stable skipped btrees'),
    TxnStat('txn_rts_delete_rle_skipped', 'rollback to stable skipping delete rle'),
    TxnStat('txn_rts_hs_removed', 'rollback to stable updates removed from history store'),
    TxnStat('txn_rts_hs_removed_dryrun', 'rollback to stable updates that would have been removed from history store in non-dryrun mode'),
    TxnStat('txn_rts_hs_restore_tombstones', 'rollback to stable restored tombstones from history store'),
    TxnStat('txn_rts_hs_restore_tombstones_dryrun', 'rollback to stable tombstones from history store that would have been restored in non-dryrun mode'),
    TxnStat('txn_rts_hs_restore_updates', 'rollback to stable restored updates from history store'),
    TxnStat('txn_rts_hs_restore_updates_dryrun', 'rollback to stable updates from history store that would have been restored in non-dryrun mode'),
    TxnStat('txn_rts_hs_stop_older_than_newer_start', 'rollback to stable history store records with stop timestamps older than newer records'),
    TxnStat('txn_rts_inconsistent_ckpt', 'rollback to stable inconsistent checkpoint'),
    TxnStat('txn_rts_keys_removed', 'rollback to stable keys removed'),
    TxnStat('txn_rts_keys_removed_dryrun', 'rollback to stable keys that would have been removed in non-dryrun mode'),
    TxnStat('txn_rts_keys_restored', 'rollback to stable keys restored'),
    TxnStat('txn_rts_keys_restored_dryrun', 'rollback to stable keys that would have been restored in non-dryrun mode'),
    TxnStat('txn_rts_prepared_fast_truncate', 'rollback to stable rolled back prepared fast truncations'),
    TxnStat('txn_rts_prepared_fast_truncate_dryrun', 'rollback to stable prepared fast truncations that would have been rolled back in non-dryrun mode'),
    TxnStat('txn_rts_stable_rle_skipped', 'rollback to stable skipping stable rle'),
    TxnStat('txn_rts_sweep_hs_keys', 'rollback to stable sweeping history store keys'),
    TxnStat('txn_rts_sweep_hs_keys_dryrun', 'rollback to stable history store keys that would have been swept in non-dryrun mode'),
    TxnStat('txn_update_conflict', 'update conflicts'),
]

##########################################
# Session statistics
##########################################
session_stats = [
    SessionStat('bytes_read', 'bytes read into cache'),
    SessionStat('bytes_write', 'bytes written from cache'),
    SessionStat('cache_time', 'time waiting for cache (usecs)'),
    SessionStat('cache_time_interruptible', 'time waiting for cache interruptible eviction (usecs)'),
    SessionStat('cache_time_mandatory', 'time waiting for mandatory cache eviction (usecs)'),
    SessionStat('cursor_next_entries_skipped', 'Total number of entries skipped by cursor next calls, excluding history store and metadata'),
    SessionStat('cursor_prev_entries_skipped', 'Total number of entries skipped by cursor prev calls, excluding history store and metadata'),
    SessionStat('lock_dhandle_wait', 'dhandle lock wait time (usecs)'),
    SessionStat('lock_schema_wait', 'schema lock wait time (usecs)'),
    SessionStat('read_time', 'page read from disk to cache time (usecs)'),
    SessionStat('txn_bytes_dirty', 'dirty bytes in this txn, from both updates and fast-truncate', 'no_clear,no_scale,size'),
    SessionStat('txn_truncate_bytes_dirty', 'dirty bytes pinned by fast-truncate in this txn', 'no_clear,no_scale,size'),
    SessionStat('txn_updates', 'number of updates in this txn', 'no_clear,no_scale,size'),
    SessionStat('txn_updates_bytes_dirty', 'dirty bytes from updates in this txn', 'no_clear,no_scale,size'),
    SessionStat('write_time', 'page write from cache to disk time (usecs)'),
]
