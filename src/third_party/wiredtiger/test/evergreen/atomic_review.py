#!/usr/bin/env python3
#
# Copyright (c) 2014-present MongoDB, Inc.
# Copyright (c) 2008-2014 WiredTiger, Inc.
#    All rights reserved.
#
# See the file LICENSE for redistribution information.

import json
import os
import re
import sys
from urllib.request import Request, urlopen

TEAM = 'storage-engines-atomics-reviewers'
HEADERS = {'src/include/gcc.h', 'src/include/msvc.h', 'src/include/hardware.h'}
TOKENS = re.compile(r'\b(?:__wt_atomic\w*|__wt_tsan\w*|__tsan_\w*|WT_\w*BARRIER\w*|'
    r'WT_READ_ONCE|WT_WRITE_ONCE|__atomic_\w*|__sync_\w*|__ATOMIC_\w*|TSAN_BUILD)\b|'
    r'no_sanitize[^\n]*thread')


def needs_review(url):
    # Ignore unchanged context and hunk headers when looking for atomic changes.
    return any(file['filename'] in HEADERS or file.get('previous_filename') in HEADERS or
        any(TOKENS.search(line[1:]) for line in file.get('patch', '').splitlines()
            if line.startswith(('+', '-'))) for file in api_list(f'{url}/files'))


def api(url, body=None):
    headers = {'Authorization': f"Bearer {os.environ['GITHUB_TOKEN']}",
        'Accept': 'application/vnd.github+json', 'Content-Type': 'application/json'}
    data = json.dumps(body).encode() if body is not None else None

    with urlopen(Request(url, data=data, headers=headers), timeout=30) as response:
        if response.status != (200 if body is None else 201):
            raise ValueError(f'Unexpected HTTP status: {response.status}')

        return json.load(response), response.headers.get('Link', '')


def api_list(url):
    items = []
    next_page = f'{url}?per_page=100'
    while next_page:
        page, links = api(next_page)
        if not isinstance(page, list):
            raise ValueError('Expected a list from GitHub')
        items.extend(page)

        next_link = re.search(r'<([^>]+)>;\s*rel="next"', links)
        next_page = next_link.group(1) if next_link else None

    return items


def review_covered_by_team(url, pr):
    reviewers = {review['user']['login'] for review in api_list(f'{url}/reviews')
        if review['state'] in ('APPROVED', 'CHANGES_REQUESTED', 'COMMENTED', 'PENDING')}
    reviewers.update(reviewer['login'] for reviewer in pr['requested_reviewers'])
    if not reviewers:
        return False

    members = api_list(f'https://api.github.com/orgs/wiredtiger/teams/{TEAM}/members')
    return any(member['login'] in reviewers for member in members)


def run(number):
    url = f'https://api.github.com/repos/wiredtiger/wiredtiger/pulls/{int(number)}'
    pr, _ = api(url)
    if pr['state'] == 'closed':
        return
    if pr['state'] != 'open':
        raise ValueError(f"Unexpected PR state: {pr['state']}")
    if pr['draft']:
        print('Skipping draft PR')
        return

    needed = needs_review(url)
    requested = any(team['slug'] == TEAM for team in pr['requested_teams'])
    print(f'Expert review needed: {needed}; already requested: {requested}')

    # Preserve existing requests because GitHub does not identify who requested the team here.
    if needed and not requested:
        if review_covered_by_team(url, pr):
            print('Expert review already completed or pending with a team member')
            return

        pr, _ = api(f'{url}/requested_reviewers',
            body={'reviewers': [], 'team_reviewers': [TEAM]})

        if not any(team['slug'] == TEAM for team in pr['requested_teams']):
            raise ValueError('GitHub did not apply the expected review request')

        print(f'POST: review request for @wiredtiger/{TEAM}')


if __name__ == '__main__':
    run(sys.argv[1])
