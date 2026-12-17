/*-
 * Copyright (c) 2014-present MongoDB, Inc.
 * Copyright (c) 2008-2014 WiredTiger, Inc.
 *	All rights reserved.
 *
 * See the file LICENSE for redistribution information.
 */

#include "wt_internal.h"

/*
 * __wti_layered_table_manager_init --
 *     Initialize the layered table manager.
 */
int
__wti_layered_table_manager_init(WT_SESSION_IMPL *session)
{
    /* FIXME-WT-19367: Allocate the btree ID to layered table map. */
    WT_UNUSED(session);
    return (0);
}

/*
 * __wti_layered_table_manager_destroy --
 *     Destroy the layered table manager.
 */
void
__wti_layered_table_manager_destroy(WT_SESSION_IMPL *session)
{
    /* FIXME-WT-19367: Free the btree ID to layered table map. */
    WT_UNUSED(session);
}
