## 1. Collection setup
100 documents of the form
```json
{ "_id" : 0, "a" : 0, "b" : 0, "c" : 0, "d" : 0, "e" : 0 }
```
Indexes
```json
[
	{
		"a" : 1
	},
	{
		"b" : 1
	},
	{
		"d" : 1,
		"c" : 1
	},
	{
		"e" : 1,
		"c" : 1
	},
	{
		"t" : "text"
	}
]
```
## 2. Scans
### Collection scan
`{ "find" : "explain_plan_summary_md", "filter" : { } }`
```json
[ "COLLSCAN" ]
```
### Index scan
`{ "find" : "explain_plan_summary_md", "filter" : { "a" : 1 } }`
```json
[ "IXSCAN { a: 1 }" ]
```
### Count scan
`{ "count" : "explain_plan_summary_md", "query" : { "a" : 1 } }`
```json
[ "COUNT_SCAN { a: 1 }" ]
```
### Distinct scan
`{ "distinct" : "explain_plan_summary_md", "key" : "a" }`
```json
[ "DISTINCT_SCAN { a: 1 }" ]
```
### Aggregation
`{ "aggregate" : "explain_plan_summary_md", "pipeline" : [ { "$match" : { "a" : 1 } }, { "$group" : { "_id" : "$b" } } ], "cursor" : { } }`
```json
[ "IXSCAN { a: 1 }" ]
```
## 3. Express
### Find
`{ "find" : "explain_plan_summary_md", "filter" : { "_id" : 1 } }`
```json
[ "EXPRESS_IXSCAN { _id: 1 }" ]
```
### Update
`{ "update" : "explain_plan_summary_md", "updates" : [ { "q" : { "_id" : 1 }, "u" : { "$set" : { "f" : 1 } } } ] }`
```json
[ "EXPRESS_IXSCAN { _id: 1 },EXPRESS_UPDATE" ]
```
### Delete
`{ "delete" : "explain_plan_summary_md", "deletes" : [ { "q" : { "_id" : 1 }, "limit" : 1 } ] }`
```json
[ "EXPRESS_IXSCAN { _id: 1 },EXPRESS_DELETE" ]
```
## 4. Index unions and intersections
### Index union
`{ "find" : "explain_plan_summary_md", "filter" : { "$or" : [ { "a" : 1 }, { "b" : 1 } ] } }`
```json
[ "OR(IXSCAN { a: 1 }, IXSCAN { b: 1 })" ]
```
### Sorted index union
`{ "find" : "explain_plan_summary_md", "filter" : { "$or" : [ { "d" : 1 }, { "e" : 1 } ] }, "sort" : { "c" : 1 } }`
```json
[ "SORT_MERGE(IXSCAN { d: 1, c: 1 }, IXSCAN { e: 1, c: 1 })" ]
```
### Index union of a sorted index intersection
`{ "find" : "explain_plan_summary_md", "filter" : { "$or" : [ { "a" : 1, "b" : 1 }, { "b" : 2 } ] }, "querySettings" : { "queryKnobs" : { "forceIntersectionPlans" : true, "plannerEnableSortIndexIntersection" : true } } }`
```json
[ "OR(AND_SORTED(IXSCAN { a: 1 }, IXSCAN { b: 1 }), IXSCAN { b: 1 })" ]
```
### Hashed index intersection
`{ "find" : "explain_plan_summary_md", "filter" : { "a" : { "$gt" : 1 }, "b" : { "$gt" : 1 } }, "querySettings" : { "queryKnobs" : { "forceIntersectionPlans" : true, "plannerEnableHashIntersection" : true } } }`
```json
[ "AND_HASH(IXSCAN { b: 1 }, IXSCAN { a: 1 })" ]
```
### Scored text index union
`{ "find" : "explain_plan_summary_md", "filter" : { "$text" : { "$search" : "foo bar" } }, "projection" : { "score" : { "$meta" : "textScore" } } }`
```json
[
	"TEXT_OR(IXSCAN { _fts: \"text\", _ftsx: 1 }, IXSCAN { _fts: \"text\", _ftsx: 1 })"
]
```
