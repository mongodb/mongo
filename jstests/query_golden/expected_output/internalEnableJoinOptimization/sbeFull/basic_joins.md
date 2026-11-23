## 1. Basic example where $lookup subpipeline contains multiple $match stages
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$match" : {
						"d" : {
							"$lt" : 3
						}
					}
				},
				{
					"$match" : {
						"c" : "blah"
					}
				},
				{
					"$match" : {
						"_id" : {
							"$gt" : 0
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } }, { "_id" : { "$gt" : 0 } } ] }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } }, { "_id" : { "$gt" : 0 } } ] }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } }, { "_id" : { "$gt" : 0 } } ] }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } }, { "_id" : { "$gt" : 0 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } }, { "_id" : { "$gt" : 0 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } }, { "_id" : { "$gt" : 0 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } }, { "_id" : { "$gt" : 0 } } ] }
```
## 2. Basic example with two joins
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b"
		}
	},
	{
		"$unwind" : "$y"
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  HASH_JOIN [y.b = b]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
## 3. Basic example with two joins and suffix
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b"
		}
	},
	{
		"$unwind" : "$y"
	},
	{
		"$sortByCount" : "$y.b"
	}
]
```
### Results
```json
{ "_id" : "bar", "count" : 14 }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [x.a = a]
  |  |
  |  HASH_JOIN [y.b = b]
  |  |  |
  |  |  PROJECTION_SIMPLE
  |  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
## 4. Example with two joins, suffix, and sub-pipeline with un-correlated $match
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$match" : {
						"d" : {
							"$lt" : 3
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b",
			"pipeline" : [
				{
					"$match" : {
						"b" : {
							"$gt" : "aaa"
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$y"
	},
	{
		"$sortByCount" : "$x.a"
	}
]
```
### Results
```json
{ "_id" : 1, "count" : 2 }
{ "_id" : 2, "count" : 2 }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [y.b = b]
  |  |
  |  HASH_JOIN [x.a = a]
  |  |  |
  |  |  PROJECTION_SIMPLE
  |  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
  filter: { "b" : { "$gt" : "aaa" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 44
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 45
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
## 5. Example with two joins and sub-pipeline with un-correlated $match
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$match" : {
						"d" : {
							"$lt" : 3
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b",
			"pipeline" : [
				{
					"$match" : {
						"b" : {
							"$gt" : "aaa"
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$y"
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [y.b = b]
  |  |
  |  HASH_JOIN [x.a = a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
  filter: { "b" : { "$gt" : "aaa" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 44
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
## 6. Example with two joins, suffix, and sub-pipeline with un-correlated $match and $match prefix
### No join opt
### Pipeline
```json
[
	{
		"$match" : {
			"a" : {
				"$gt" : 1
			}
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$match" : {
						"d" : {
							"$lt" : 3
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b",
			"pipeline" : [
				{
					"$match" : {
						"b" : {
							"$gt" : "aaa"
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$y"
	},
	{
		"$sortByCount" : "$x.a"
	}
]
```
### Results
```json
{ "_id" : 2, "count" : 2 }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [y.b = b]
  |  |
  |  NESTED_LOOP_JOIN [a = x.a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |  filter: { "d" : { "$lt" : 3 } }
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "a" : { "$gt" : 1 } }
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
  filter: { "b" : { "$gt" : "aaa" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
### With random order, seed 44
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "b" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "a" : { "$gt" : 1 } }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 45
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
### With random order, index join
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
SORT
sortPattern: { "count" : -1 }
memLimit: 104857600
type: "default"
  |
  GROUP
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "b" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
## 7. Example with two joins and sub-pipeline with un-correlated $match and $match prefix
### No join opt
### Pipeline
```json
[
	{
		"$match" : {
			"a" : {
				"$gt" : 1
			}
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$match" : {
						"d" : {
							"$lt" : 3
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b",
			"pipeline" : [
				{
					"$match" : {
						"b" : {
							"$gt" : "aaa"
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$y"
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [y.b = b]
  |  |
  |  NESTED_LOOP_JOIN [a = x.a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |  filter: { "d" : { "$lt" : 3 } }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "a" : { "$gt" : 1 } }
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
  filter: { "b" : { "$gt" : "aaa" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
### With random order, seed 44
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "a" : { "$gt" : 1 } }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : "aaa" } }
  |
  NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "a" : { "$gt" : 1 } }
```
## 8. Basic example with referencing field from previous lookup
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"as" : "z",
			"localField" : "x.c",
			"foreignField" : "c"
		}
	},
	{
		"$unwind" : "$z"
	}
]
```
### Results
```json
{ "_id" : 0, "a" : 1, "b" : "foo", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "z" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "z" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "z" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [z.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  HASH_JOIN [z.c = x.c]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [z.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [z.c = x.c]
  |  |
  |  HASH_JOIN [x.a = a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.c = z.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.c = z.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [z.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
## 9. Basic example with 3 joins & subsequent join referencing fields from previous lookups
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b"
		}
	},
	{
		"$unwind" : "$y"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"as" : "z",
			"localField" : "x.c",
			"foreignField" : "c"
		}
	},
	{
		"$unwind" : "$z"
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 }, "z" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 }, "z" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 }, "z" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 }, "z" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.c = z.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [z.c = x.c]
  |  |
  |  HASH_JOIN [x.a = a]
  |  |  |
  |  |  HASH_JOIN [y.b = b]
  |  |  |  |
  |  |  |  COLLSCAN [test.basic_joins_md]
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  |  embedAs: "y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [z.c = x.c]
  |  |
  |  HASH_JOIN [a = x.a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  HASH_JOIN [y.b = b]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [y.b = b]
  |  |
  |  HASH_JOIN [z.c = x.c]
  |  |  |
  |  |  HASH_JOIN [a = x.a]
  |  |  |  |
  |  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  |  embedAs: "x"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.c = z.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
INDEXED_NESTED_LOOP_JOIN [b = y.b]
probePredicates: [ "b = b" ]
  |  |
  |  FETCH [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  |
  |  INDEX_PROBE [test.basic_joins_md_foreign2]
  |  keyPattern: { "b" : 1 }
  |  indexName: "b_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.c = z.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [x.c = z.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
## 10. Basic example with 3 joins & subsequent join referencing nested paths
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"as" : "w.y",
			"localField" : "x.c",
			"foreignField" : "c"
		}
	},
	{
		"$unwind" : "$w.y"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "k.y.z",
			"localField" : "w.y.d",
			"foreignField" : "d"
		}
	},
	{
		"$unwind" : "$k.y.z"
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "k" : { "y" : { "z" : { "_id" : 0, "b" : "bar", "d" : 2 } } }, "w" : { "y" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }, "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [w.y.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [w.y.d = k.y.z.d]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "k.y.z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "w.y"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  HASH_JOIN [x.c = w.y.c]
  |  |  |
  |  |  HASH_JOIN [w.y.d = k.y.z.d]
  |  |  |  |
  |  |  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  |  |  embedAs: "k.y.z"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  |  embedAs: "w.y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [w.y.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [w.y.d = k.y.z.d]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "k.y.z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "w.y"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [k.y.z.d = w.y.d]
  |  |
  |  NESTED_LOOP_JOIN [x.c = w.y.c]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  |  embedAs: "w.y"
  |  |  direction: "forward"
  |  |
  |  HASH_JOIN [a = x.a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "k.y.z"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [w.y.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [w.y.d = k.y.z.d]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "k.y.z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "w.y"
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [w.y.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [w.y.d = k.y.z.d]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "k.y.z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "w.y"
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [w.y.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [w.y.d = k.y.z.d]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "k.y.z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "w.y"
  direction: "forward"
```
## 11. Basic example with a $project including a field from the base collection
### No join opt
### Pipeline
```json
[
	{
		"$project" : {
			"a" : 1,
			"b" : 1
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b"
		}
	},
	{
		"$unwind" : "$y"
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "_id" : true, "a" : true, "b" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  HASH_JOIN [y.b = b]
  |  |  |
  |  |  PROJECTION_SIMPLE
  |  |  transformBy: { "_id" : true, "a" : true, "b" : true }
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "_id" : true, "a" : true, "b" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "_id" : true, "a" : true, "b" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "_id" : true, "a" : true, "b" : true }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "_id" : true, "a" : true, "b" : true }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "_id" : true, "a" : true, "b" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
## 12. Basic example with a $project + rename adding synthetic fields
### No join opt
### Pipeline
```json
[
	{
		"$project" : {
			"a" : "my-computed-field",
			"extra" : "$a"
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "extra",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"as" : "z",
			"localField" : "x.c",
			"foreignField" : "c"
		}
	},
	{
		"$unwind" : "$z"
	}
]
```
### Results
```json
{ "_id" : 0, "a" : "my-computed-field", "extra" : 1, "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "z" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "_id" : 1, "a" : "my-computed-field", "extra" : 1, "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "z" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "_id" : 2, "a" : "my-computed-field", "extra" : 2, "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "z" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
{ "_id" : 2, "a" : "my-computed-field", "extra" : 2, "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 3, "a" : "my-computed-field", "extra" : null, "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 3, "a" : "my-computed-field", "extra" : null, "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 4, "a" : "my-computed-field", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "_id" : 4, "a" : "my-computed-field", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = extra]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [z.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [extra = x.a]
  |  |
  |  HASH_JOIN [z.c = x.c]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  PROJECTION_DEFAULT
  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [x.a = extra]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [z.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [z.c = x.c]
  |  |
  |  HASH_JOIN [x.a = extra]
  |  |  |
  |  |  PROJECTION_DEFAULT
  |  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [x.a = extra]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.c = z.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [x.a = extra]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.c = z.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [x.a = extra]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [z.c = x.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
## 13. Basic example with a $project + rename adding synthetic fields
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"pipeline" : [
				{
					"$project" : {
						"a" : "my-computed-field",
						"extra" : "$a"
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"as" : "z",
			"localField" : "x.c",
			"foreignField" : "c"
		}
	},
	{
		"$unwind" : "$z"
	},
	{
		"$match" : {
			"$expr" : {
				"$eq" : [
					"$x.extra",
					"$a"
				]
			}
		}
	}
]
```
### Results
```json

```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
EQ_LOOKUP_UNWIND
foreignCollection: "test.basic_joins_md_foreign3"
localField: "x.c"
foreignField: "c"
asField: "z"
strategy: "HashJoin"
unwinding: { "preserveNullAndEmptyArrays" : false, "includeArrayIndex" : "" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  direction: "forward"
  |
  HASH_JOIN [a $= x.extra]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
EQ_LOOKUP_UNWIND
foreignCollection: "test.basic_joins_md_foreign3"
localField: "x.c"
foreignField: "c"
asField: "z"
strategy: "HashJoin"
unwinding: { "preserveNullAndEmptyArrays" : false, "includeArrayIndex" : "" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  direction: "forward"
  |
  HASH_JOIN [a $= x.extra]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
EQ_LOOKUP_UNWIND
foreignCollection: "test.basic_joins_md_foreign3"
localField: "x.c"
foreignField: "c"
asField: "z"
strategy: "HashJoin"
unwinding: { "preserveNullAndEmptyArrays" : false, "includeArrayIndex" : "" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  direction: "forward"
  |
  HASH_JOIN [a $= x.extra]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
EQ_LOOKUP_UNWIND
foreignCollection: "test.basic_joins_md_foreign3"
localField: "x.c"
foreignField: "c"
asField: "z"
strategy: "HashJoin"
unwinding: { "preserveNullAndEmptyArrays" : false, "includeArrayIndex" : "" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  direction: "forward"
  |
  HASH_JOIN [a $= x.extra]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
EQ_LOOKUP_UNWIND
foreignCollection: "test.basic_joins_md_foreign3"
localField: "x.c"
foreignField: "c"
asField: "z"
strategy: "HashJoin"
unwinding: { "preserveNullAndEmptyArrays" : false, "includeArrayIndex" : "" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a $= x.extra]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
EQ_LOOKUP_UNWIND
foreignCollection: "test.basic_joins_md_foreign3"
localField: "x.c"
foreignField: "c"
asField: "z"
strategy: "HashJoin"
unwinding: { "preserveNullAndEmptyArrays" : false, "includeArrayIndex" : "" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a $= x.extra]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
EQ_LOOKUP_UNWIND
foreignCollection: "test.basic_joins_md_foreign3"
localField: "x.c"
foreignField: "c"
asField: "z"
strategy: "HashJoin"
unwinding: { "preserveNullAndEmptyArrays" : false, "includeArrayIndex" : "" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  direction: "forward"
  |
  HASH_JOIN [a $= x.extra]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : { "$const" : "my-computed-field" }, "extra" : "$a" }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 14. Example with a cycle in the join graph
### No join opt
### Pipeline
```json
[
	{
		"$match" : {
			"b" : "foo"
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "a",
			"foreignField" : "_id"
		}
	},
	{
		"$unwind" : "$y"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"as" : "z",
			"localField" : "a",
			"foreignField" : "_id"
		}
	},
	{
		"$unwind" : "$z"
	}
]
```
### Results
```json
{ "_id" : 0, "a" : 1, "b" : "foo", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 }, "z" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a,y._id = x.a,z._id = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = z._id,y._id = z._id]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = y._id]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "b" : { "$eq" : "foo" } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a,x.a = y._id,x.a = z._id]
  |  |
  |  HASH_JOIN [z._id = a,z._id = y._id]
  |  |  |
  |  |  NESTED_LOOP_JOIN [a = y._id]
  |  |  |  |
  |  |  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  |  |  embedAs: "y"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$eq" : "foo" } }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a,y._id = x.a,z._id = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = z._id,y._id = z._id]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = y._id]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "b" : { "$eq" : "foo" } }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [z._id = a,z._id = x.a,z._id = y._id]
  |  |
  |  INDEXED_NESTED_LOOP_JOIN [a = y._id,x.a = y._id]
  |  probePredicates: [ "a = _id" ]
  |  |  |
  |  |  FETCH [test.basic_joins_md_foreign2]
  |  |  embedAs: "y"
  |  |  |
  |  |  INDEX_PROBE [test.basic_joins_md_foreign2]
  |  |  keyPattern: { "_id" : 1 }
  |  |  indexName: "_id_"
  |  |  isMultiKey: false
  |  |  isUnique: true
  |  |  isSparse: false
  |  |  isPartial: false
  |  |
  |  NESTED_LOOP_JOIN [x.a = a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$eq" : "foo" } }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a,y._id = x.a,z._id = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [a = y._id,z._id = y._id]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [z._id = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : "foo" } }
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a,y._id = x.a,z._id = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [a = y._id,z._id = y._id]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [z._id = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : "foo" } }
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "z"
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a,y._id = x.a,z._id = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = z._id,y._id = z._id]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = y._id]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "b" : { "$eq" : "foo" } }
```
## 15. Basic example with $expr predicates
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"let" : {
				"a" : "$a"
			},
			"pipeline" : [
				{
					"$match" : {
						"$expr" : {
							"$eq" : [
								"$a",
								"$$a"
							]
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "z",
			"let" : {
				"b" : "$b"
			},
			"pipeline" : [
				{
					"$match" : {
						"$expr" : {
							"$eq" : [
								"$b",
								"$$b"
							]
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$z"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"as" : "y",
			"localField" : "x.c",
			"foreignField" : "c"
		}
	},
	{
		"$unwind" : "$y"
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "z" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "z" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "z" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "z" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "z" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "z" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "z" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "z" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "z" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "z" : { "_id" : 1, "b" : "bar", "d" : 6 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.c = y.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [b $= z.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "z"
  |  direction: "forward"
  |
  HASH_JOIN [a $= x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [y.c = x.c]
  |  |
  |  HASH_JOIN [z.b $= b]
  |  |  |
  |  |  HASH_JOIN [a $= x.a]
  |  |  |  |
  |  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  |  embedAs: "x"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "y"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [y.c = x.c]
  |  |
  |  HASH_JOIN [z.b $= b]
  |  |  |
  |  |  HASH_JOIN [a $= x.a]
  |  |  |  |
  |  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  |  embedAs: "x"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "z"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "y"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [z.b $= b]
  |  |
  |  HASH_JOIN [y.c = x.c]
  |  |  |
  |  |  HASH_JOIN [a $= x.a]
  |  |  |  |
  |  |  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  |  |  embedAs: "x"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "z"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [b $= z.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "z"
  |  direction: "forward"
  |
  HASH_JOIN [x.a $= a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.c = y.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
INDEXED_NESTED_LOOP_JOIN [b $= z.b]
probePredicates: [ "b $= b" ]
  |  |
  |  FETCH [test.basic_joins_md_foreign2]
  |  embedAs: "z"
  |  |
  |  INDEX_PROBE [test.basic_joins_md_foreign2]
  |  keyPattern: { "b" : 1 }
  |  indexName: "b_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  HASH_JOIN [x.a $= a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.c = y.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [x.c = y.c]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [b $= z.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "z"
  |  direction: "forward"
  |
  HASH_JOIN [a $= x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 16. Example with a $lookup with no join predicate but the rest of the pipeline establishes a connected join graph. 
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "coll12",
			"pipeline" : [ ]
		}
	},
	{
		"$unwind" : "$coll12"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"let" : {
				"a" : "$a",
				"a12" : "$coll12.a"
			},
			"pipeline" : [
				{
					"$match" : {
						"$expr" : {
							"$and" : [
								{
									"$eq" : [
										"$a",
										"$$a"
									]
								},
								{
									"$eq" : [
										"$a",
										"$$a12"
									]
								}
							]
						}
					}
				}
			],
			"as" : "coll13"
		}
	},
	{
		"$unwind" : "$coll13"
	}
]
```
### Results
```json

```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [coll13.a $= coll12.a,a = coll12.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "coll12"
  |  direction: "forward"
  |
  HASH_JOIN [coll13.a $= a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "coll13"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [coll12.a $= coll13.a,coll12.a = a]
  |  |
  |  HASH_JOIN [coll13.a $= a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "coll13"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "coll12"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [coll12.a $= coll13.a,coll12.a = a]
  |  |
  |  HASH_JOIN [coll13.a $= a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "coll13"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "coll12"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [coll13.a $= a,coll13.a $= coll12.a]
  |  |
  |  HASH_JOIN [coll12.a = a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "coll12"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "coll13"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [coll13.a $= a,coll12.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [coll12.a $= coll13.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "coll13"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "coll12"
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [coll13.a $= a,coll12.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  HASH_JOIN [coll12.a $= coll13.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "coll13"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "coll12"
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [coll13.a $= coll12.a,a = coll12.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "coll12"
  |  direction: "forward"
  |
  HASH_JOIN [coll13.a $= a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign3]
  embedAs: "coll13"
  direction: "forward"
```
## 17. Projection on ambiguous field
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "d"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$project" : {
			"_id" : 0,
			"d" : 1
		}
	}
]
```
### Results
```json
{ }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "d" : true, "_id" : false }
  |
  HASH_JOIN [x.d = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "d" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "d" : true, "_id" : false }
  |
  HASH_JOIN [x.d = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "d" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "d" : true, "_id" : false }
  |
  HASH_JOIN [x.d = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "d" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "x"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "d" : true, "_id" : false }
  |
  HASH_JOIN [a = x.d]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "d" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "d" : true, "_id" : false }
  |
  NESTED_LOOP_JOIN [a = x.d]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "d" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "d" : true, "_id" : false }
  |
  NESTED_LOOP_JOIN [a = x.d]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "d" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "d" : true, "_id" : false }
  |
  HASH_JOIN [x.d = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "a" : true, "d" : true, "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "x"
  direction: "forward"
```
## 18. Non-pipeline $lookup with single absorbed $match on as field
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$match" : {
			"x.c" : {
				"$eq" : "blah"
			}
		}
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
## 19. Non-pipeline $lookup with two absorbed $match stages both on as field
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$match" : {
			"x.c" : {
				"$eq" : "blah"
			}
		}
	},
	{
		"$match" : {
			"x.d" : {
				"$eq" : 2
			}
		}
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$eq" : 2 } } ] }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$eq" : 2 } } ] }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$eq" : 2 } } ] }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$eq" : 2 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$eq" : 2 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$eq" : 2 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$eq" : 2 } } ] }
```
## 20. Non-pipeline $lookup with absorbed $match on as field followed by $match on base field
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$match" : {
			"x.c" : {
				"$eq" : "blah"
			}
		}
	},
	{
		"$match" : {
			"b" : {
				"$eq" : "bar"
			}
		}
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : "bar" } }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : "bar" } }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : "bar" } }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "b" : { "$eq" : "bar" } }
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "b" : { "$eq" : "bar" } }
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "b" : { "$eq" : "bar" } }
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : "bar" } }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
## 21. Two joins where second join has absorbed filter
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b"
		}
	},
	{
		"$unwind" : "$y"
	},
	{
		"$match" : {
			"y.d" : {
				"$gt" : 2
			}
		}
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
  filter: { "d" : { "$gt" : 2 } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  HASH_JOIN [y.b = b]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "d" : { "$gt" : 2 } }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
  filter: { "d" : { "$gt" : 2 } }
```
### With random order, seed 44
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "d" : { "$gt" : 2 } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "d" : { "$gt" : 2 } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |  filter: { "d" : { "$gt" : 2 } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
  filter: { "d" : { "$gt" : 2 } }
```
## 22. $match referencing the as-field placed before the $lookup that introduces it is a base collection filter and is not absorbed into the joined collection
### No join opt
### Pipeline
```json
[
	{
		"$match" : {
			"x.c" : {
				"$eq" : "blah"
			}
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	}
]
```
### Results
```json

```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "x.c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "x.c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "x.c" : { "$eq" : "blah" } }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "x.c" : { "$eq" : "blah" } }
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "x.c" : { "$eq" : "blah" } }
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "x.c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
INDEXED_NESTED_LOOP_JOIN [a = x.a]
probePredicates: [ "a = a" ]
  |  |
  |  FETCH [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  |
  |  INDEX_PROBE [test.basic_joins_md_foreign1]
  |  keyPattern: { "a" : 1 }
  |  indexName: "a_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
  filter: { "x.c" : { "$eq" : "blah" } }
```
## 23. Pipeline $lookup with pipeline:[] and absorbed $match on as field
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [ ]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$match" : {
			"x.c" : {
				"$eq" : "blah"
			}
		}
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
## 24. Pipeline $lookup with pipeline:[$match] and absorbed $match on as field
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$match" : {
						"d" : {
							"$lt" : 3
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$match" : {
			"x.c" : {
				"$eq" : "blah"
			}
		}
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } } ] }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } } ] }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } } ] }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } } ] }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "$and" : [ { "c" : { "$eq" : "blah" } }, { "d" : { "$lt" : 3 } } ] }
```
## 25. Pipeline $lookup with correlated sub-pipeline and absorbed $match on as field
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"let" : {
				"a" : "$a"
			},
			"pipeline" : [
				{
					"$match" : {
						"$expr" : {
							"$eq" : [
								"$a",
								"$$a"
							]
						}
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$match" : {
			"x.c" : {
				"$eq" : "blah"
			}
		}
	}
]
```
### Results
```json
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a $= a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a $= a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a $= a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a $= x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a $= x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a $= x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |  filter: { "c" : { "$eq" : "blah" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [x.a $= a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
  filter: { "c" : { "$eq" : "blah" } }
```
## 26. Basic example with a $project including fields from the base collection
### No join opt
### Pipeline
```json
[
	{
		"$project" : {
			"a" : 1,
			"b" : 1,
			"notUsed" : 1
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b"
		}
	},
	{
		"$unwind" : "$y"
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 0, "b" : "bar", "d" : 2 } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4, "c" : "x", "d" : 5 }, "y" : { "_id" : 1, "b" : "bar", "d" : 6 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "_id" : true, "a" : true, "b" : true, "notUsed" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  HASH_JOIN [y.b = b]
  |  |  |
  |  |  PROJECTION_SIMPLE
  |  |  transformBy: { "_id" : true, "a" : true, "b" : true, "notUsed" : true }
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "_id" : true, "a" : true, "b" : true, "notUsed" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "_id" : true, "a" : true, "b" : true, "notUsed" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  embedAs: "x"
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "_id" : true, "a" : true, "b" : true, "notUsed" : true }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  embedAs: "y"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "_id" : true, "a" : true, "b" : true, "notUsed" : true }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  PROJECTION_SIMPLE
  |  transformBy: { "_id" : true, "a" : true, "b" : true, "notUsed" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  embedAs: "y"
  direction: "forward"
```
## 27. Basic example with a $project including join-predicate fields from foreign collections
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$project" : {
						"a" : 1
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b",
			"pipeline" : [
				{
					"$project" : {
						"b" : 1,
						"c" : 1
					}
				}
			]
		}
	},
	{
		"$unwind" : "$y"
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1 }, "y" : { "_id" : 0, "b" : "bar" } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1 }, "y" : { "_id" : 1, "b" : "bar" } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2 }, "y" : { "_id" : 0, "b" : "bar" } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2 }, "y" : { "_id" : 1, "b" : "bar" } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2 }, "y" : { "_id" : 0, "b" : "bar" } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 2, "a" : 2 }, "y" : { "_id" : 1, "b" : "bar" } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null }, "y" : { "_id" : 0, "b" : "bar" } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 3, "a" : null }, "y" : { "_id" : 1, "b" : "bar" } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4 }, "y" : { "_id" : 0, "b" : "bar" } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "_id" : 4 }, "y" : { "_id" : 1, "b" : "bar" } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null }, "y" : { "_id" : 0, "b" : "bar" } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 3, "a" : null }, "y" : { "_id" : 1, "b" : "bar" } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4 }, "y" : { "_id" : 0, "b" : "bar" } }
{ "_id" : 4, "b" : "bar", "x" : { "_id" : 4 }, "y" : { "_id" : 1, "b" : "bar" } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "y"
  transformBy: { "_id" : true, "b" : true, "c" : true }
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  HASH_JOIN [y.b = b]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : true, "b" : true, "c" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : true, "a" : true }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "y"
  transformBy: { "_id" : true, "b" : true, "c" : true }
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : true, "b" : true, "c" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : true, "a" : true }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : true, "b" : true, "c" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : true, "b" : true, "c" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : true }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  HASH_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "y"
  transformBy: { "_id" : true, "b" : true, "c" : true }
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  direction: "forward"
```
## 28. $project as only stage in subpipeline (no $match), excluding non-join-predicate fields
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$project" : {
						"_id" : 0,
						"c" : 0
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	}
]
```
### Results
```json
{ "_id" : 0, "a" : 1, "b" : "foo", "x" : { "a" : 1, "d" : 1 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "a" : 1, "d" : 1 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "a" : 2, "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "a" : 2, "d" : 3 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "a" : null, "d" : 4 } }
{ "_id" : 3, "a" : null, "b" : "bar", "x" : { "d" : 5 } }
{ "_id" : 4, "b" : "bar", "x" : { "a" : null, "d" : 4 } }
{ "_id" : 4, "b" : "bar", "x" : { "d" : 5 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 29. $project in prefix including only the join-predicate field with single join
### No join opt
### Pipeline
```json
[
	{
		"$project" : {
			"_id" : 0,
			"a" : 1
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$x"
	}
]
```
### Results
```json
{ "a" : 1, "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "a" : 1, "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "a" : 2, "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
{ "a" : 2, "x" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
{ "a" : null, "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 } }
{ "a" : null, "x" : { "_id" : 4, "c" : "x", "d" : 5 } }
{ "x" : { "_id" : 3, "a" : null, "c" : "x", "d" : 4 } }
{ "x" : { "_id" : 4, "c" : "x", "d" : 5 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  embedAs: "x"
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  transformBy: { "a" : true, "_id" : false }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 30. Subpipeline with $match followed by multi-field $project excluding non-join fields
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$match" : {
						"d" : {
							"$lt" : 3
						}
					}
				},
				{
					"$project" : {
						"_id" : 0,
						"c" : 0
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	}
]
```
### Results
```json
{ "_id" : 0, "a" : 1, "b" : "foo", "x" : { "a" : 1, "d" : 1 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "a" : 1, "d" : 1 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "a" : 2, "d" : 2 } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : false, "c" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : false, "c" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : false, "c" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 44
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, seed 45
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false, "c" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : false, "c" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
## 31. Two joins: first with $match and $project subpipeline, second with $project-only subpipeline
### No join opt
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$match" : {
						"d" : {
							"$lt" : 3
						}
					}
				},
				{
					"$project" : {
						"_id" : 0
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign2",
			"as" : "y",
			"localField" : "b",
			"foreignField" : "b",
			"pipeline" : [
				{
					"$project" : {
						"_id" : 0,
						"d" : 0
					}
				}
			]
		}
	},
	{
		"$unwind" : "$y"
	}
]
```
### Results
```json
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "b" : "bar" } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "a" : 1, "c" : "zoo", "d" : 1 }, "y" : { "b" : "bar" } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "b" : "bar" } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "a" : 2, "c" : "blah", "d" : 2 }, "y" : { "b" : "bar" } }
```
### With bottom-up plan enumeration (left-deep)
usedJoinOptimization: true

```
HASH_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false, "d" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With bottom-up plan enumeration (right-deep)
usedJoinOptimization: true

```
HASH_JOIN [y.b = b]
  |  |
  |  HASH_JOIN [x.a = a]
  |  |  |
  |  |  COLLSCAN [test.basic_joins_md]
  |  |  direction: "forward"
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  PROJECTION_SIMPLE
  embedAs: "y"
  transformBy: { "_id" : false, "d" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign2]
  direction: "forward"
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false, "d" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 44
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false, "d" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
### With random order, seed 45
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false, "d" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With random order, index join
usedJoinOptimization: true

```
HASH_JOIN [a = x.a]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "x"
  |  transformBy: { "_id" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign1]
  |  direction: "forward"
  |  filter: { "d" : { "$lt" : 3 } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false, "d" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
### With bottom-up plan enumeration and indexes
usedJoinOptimization: true

```
HASH_JOIN [b = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false, "d" : false }
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign2]
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "x"
  transformBy: { "_id" : false }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
  filter: { "d" : { "$lt" : 3 } }
```
## 32. Hinted INLJ with a $project
### No join opt
### Pipeline
```json
[
	{
		"$_internalJoinHint" : {
			"perSubsetLevelMode" : [
				{
					"level" : NumberInt(0),
					"mode" : "CHEAPEST"
				},
				{
					"level" : NumberInt(1),
					"hint" : {
						"node" : NumberInt(1),
						"method" : "INLJ",
						"isLeftChild" : false
					},
					"mode" : "CHEAPEST"
				}
			]
		}
	},
	{
		"$project" : {
			"a" : 1,
			"computed" : "foo"
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$project" : {
						"a" : 1,
						"computed" : "bar"
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$project" : {
			"_id" : 0,
			"x._id" : 0
		}
	}
]
```
### Results
```json
{ "a" : 1, "computed" : "foo", "x" : { "a" : 1, "computed" : "bar" } }
{ "a" : 1, "computed" : "foo", "x" : { "a" : 1, "computed" : "bar" } }
{ "a" : 1, "computed" : "foo", "x" : { "a" : 1, "computed" : "bar" } }
{ "a" : 1, "computed" : "foo", "x" : { "a" : 1, "computed" : "bar" } }
{ "a" : 2, "computed" : "foo", "x" : { "a" : 2, "computed" : "bar" } }
{ "a" : null, "computed" : "foo", "x" : { "a" : null, "computed" : "bar" } }
{ "a" : null, "computed" : "foo", "x" : { "computed" : "bar" } }
{ "computed" : "foo", "x" : { "a" : null, "computed" : "bar" } }
{ "computed" : "foo", "x" : { "computed" : "bar" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false } }
  |
  INDEXED_NESTED_LOOP_JOIN [a = x.a]
  probePredicates: [ "a = a" ]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "a" : true, "computed" : { "$const" : "bar" } }
  |  |
  |  FETCH [test.basic_joins_md]
  |  |
  |  INDEX_PROBE [test.basic_joins_md]
  |  keyPattern: { "a" : 1 }
  |  indexName: "a_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  PROJECTION_DEFAULT
  transformBy: { "_id" : true, "a" : true, "computed" : { "$const" : "foo" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 33. Hinted INLJ with a $project, reverse order
### No join opt
### Pipeline
```json
[
	{
		"$_internalJoinHint" : {
			"perSubsetLevelMode" : [
				{
					"level" : NumberInt(0),
					"mode" : "CHEAPEST"
				},
				{
					"level" : NumberInt(1),
					"hint" : {
						"node" : NumberInt(1),
						"method" : "INLJ",
						"isLeftChild" : true
					},
					"mode" : "CHEAPEST"
				}
			]
		}
	},
	{
		"$project" : {
			"a" : 1,
			"computed" : "y"
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$project" : {
						"a" : 1,
						"computed" : "x"
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$project" : {
			"_id" : 0,
			"x._id" : 0
		}
	}
]
```
### Results
```json
{ "a" : 1, "computed" : "y", "x" : { "a" : 1, "computed" : "x" } }
{ "a" : 1, "computed" : "y", "x" : { "a" : 1, "computed" : "x" } }
{ "a" : 1, "computed" : "y", "x" : { "a" : 1, "computed" : "x" } }
{ "a" : 1, "computed" : "y", "x" : { "a" : 1, "computed" : "x" } }
{ "a" : 2, "computed" : "y", "x" : { "a" : 2, "computed" : "x" } }
{ "a" : null, "computed" : "y", "x" : { "a" : null, "computed" : "x" } }
{ "a" : null, "computed" : "y", "x" : { "computed" : "x" } }
{ "computed" : "y", "x" : { "a" : null, "computed" : "x" } }
{ "computed" : "y", "x" : { "computed" : "x" } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false } }
  |
  INDEXED_NESTED_LOOP_JOIN [x.a = a]
  probePredicates: [ "x.a = a" ]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "_id" : true, "a" : true, "computed" : { "$const" : "y" } }
  |  |
  |  FETCH [test.basic_joins_md]
  |  |
  |  INDEX_PROBE [test.basic_joins_md]
  |  keyPattern: { "a" : 1 }
  |  indexName: "a_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  PROJECTION_DEFAULT
  embedAs: "x"
  transformBy: { "_id" : true, "a" : true, "computed" : { "$const" : "x" } }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 34. Hinted INLJ with a $project + rename on predicate
### No join opt
### Pipeline
```json
[
	{
		"$_internalJoinHint" : {
			"perSubsetLevelMode" : [
				{
					"level" : NumberInt(0),
					"mode" : "CHEAPEST"
				},
				{
					"level" : NumberInt(1),
					"hint" : {
						"node" : NumberInt(1),
						"method" : "INLJ",
						"isLeftChild" : false
					},
					"mode" : "CHEAPEST"
				}
			]
		}
	},
	{
		"$project" : {
			"m" : "$a"
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md",
			"as" : "x",
			"localField" : "m",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$project" : {
						"n" : "$a"
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$project" : {
			"_id" : 0,
			"x._id" : 0
		}
	}
]
```
### Results
```json
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 2, "x" : { "n" : 2 } }
{ "m" : null, "x" : { "n" : null } }
{ "m" : null, "x" : { } }
{ "x" : { "n" : null } }
{ "x" : { } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false } }
  |
  INDEXED_NESTED_LOOP_JOIN [m = x.n]
  probePredicates: [ "m = a" ]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "n" : "$a" }
  |  |
  |  FETCH [test.basic_joins_md]
  |  |
  |  INDEX_PROBE [test.basic_joins_md]
  |  keyPattern: { "a" : 1 }
  |  indexName: "a_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  PROJECTION_DEFAULT
  transformBy: { "_id" : true, "m" : "$a" }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 35. Hinted INLJ with a $project + rename on predicate, reverse order
### No join opt
### Pipeline
```json
[
	{
		"$_internalJoinHint" : {
			"perSubsetLevelMode" : [
				{
					"level" : NumberInt(0),
					"mode" : "CHEAPEST"
				},
				{
					"level" : NumberInt(1),
					"hint" : {
						"node" : NumberInt(1),
						"method" : "INLJ",
						"isLeftChild" : true
					},
					"mode" : "CHEAPEST"
				}
			]
		}
	},
	{
		"$project" : {
			"m" : "$a"
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md",
			"as" : "x",
			"localField" : "m",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$project" : {
						"n" : "$a"
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$project" : {
			"_id" : 0,
			"x._id" : 0
		}
	}
]
```
### Results
```json
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 2, "x" : { "n" : 2 } }
{ "m" : null, "x" : { "n" : null } }
{ "m" : null, "x" : { } }
{ "x" : { "n" : null } }
{ "x" : { } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false } }
  |
  INDEXED_NESTED_LOOP_JOIN [x.n = m]
  probePredicates: [ "x.n = a" ]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "_id" : true, "m" : "$a" }
  |  |
  |  FETCH [test.basic_joins_md]
  |  |
  |  INDEX_PROBE [test.basic_joins_md]
  |  keyPattern: { "a" : 1 }
  |  indexName: "a_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  PROJECTION_DEFAULT
  embedAs: "x"
  transformBy: { "_id" : true, "n" : "$a" }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 36. Hinted INLJ with a $project + rename + trailing $match
### No join opt
### Pipeline
```json
[
	{
		"$_internalJoinHint" : {
			"perSubsetLevelMode" : [
				{
					"level" : NumberInt(0),
					"mode" : "CHEAPEST"
				},
				{
					"level" : NumberInt(1),
					"hint" : {
						"node" : NumberInt(1),
						"method" : "INLJ",
						"isLeftChild" : false
					},
					"mode" : "CHEAPEST"
				}
			]
		}
	},
	{
		"$project" : {
			"m" : "$a"
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md",
			"as" : "x",
			"pipeline" : [
				{
					"$project" : {
						"n" : "$a"
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$match" : {
			"$expr" : {
				"$eq" : [
					"$m",
					"$x.n"
				]
			}
		}
	},
	{
		"$project" : {
			"_id" : 0,
			"x._id" : 0
		}
	}
]
```
### Results
```json
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 2, "x" : { "n" : 2 } }
{ "m" : null, "x" : { "n" : null } }
{ "x" : { } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false } }
  |
  INDEXED_NESTED_LOOP_JOIN [m $= x.n]
  probePredicates: [ "m $= a" ]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "_id" : true, "n" : "$a" }
  |  |
  |  FETCH [test.basic_joins_md]
  |  |
  |  INDEX_PROBE [test.basic_joins_md]
  |  keyPattern: { "a" : 1 }
  |  indexName: "a_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  PROJECTION_DEFAULT
  transformBy: { "_id" : true, "m" : "$a" }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 37. Hinted INLJ with a $project + rename + trailing $match, reverse order
### No join opt
### Pipeline
```json
[
	{
		"$_internalJoinHint" : {
			"perSubsetLevelMode" : [
				{
					"level" : NumberInt(0),
					"mode" : "CHEAPEST"
				},
				{
					"level" : NumberInt(1),
					"hint" : {
						"node" : NumberInt(1),
						"method" : "INLJ",
						"isLeftChild" : true
					},
					"mode" : "CHEAPEST"
				}
			]
		}
	},
	{
		"$project" : {
			"m" : "$a"
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md",
			"as" : "x",
			"pipeline" : [
				{
					"$project" : {
						"n" : "$a"
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$match" : {
			"$expr" : {
				"$eq" : [
					"$m",
					"$x.n"
				]
			}
		}
	},
	{
		"$project" : {
			"_id" : 0,
			"x._id" : 0
		}
	}
]
```
### Results
```json
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 1, "x" : { "n" : 1 } }
{ "m" : 2, "x" : { "n" : 2 } }
{ "m" : null, "x" : { "n" : null } }
{ "x" : { } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false } }
  |
  INDEXED_NESTED_LOOP_JOIN [x.n $= m]
  probePredicates: [ "x.n $= a" ]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "_id" : true, "m" : "$a" }
  |  |
  |  FETCH [test.basic_joins_md]
  |  |
  |  INDEX_PROBE [test.basic_joins_md]
  |  keyPattern: { "a" : 1 }
  |  indexName: "a_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  PROJECTION_DEFAULT
  embedAs: "x"
  transformBy: { "_id" : true, "n" : "$a" }
  |
  COLLSCAN [test.basic_joins_md]
  direction: "forward"
```
## 38. Forced NLJ with a renaming $project in the sub-pipeline and a later join on the renamed field
### No join opt
### Pipeline
```json
[
	{
		"$_internalJoinHint" : {
			"perSubsetLevelMode" : [
				{
					"level" : NumberInt(0),
					"mode" : "CHEAPEST",
					"hint" : {
						"node" : NumberInt(1)
					}
				},
				{
					"level" : NumberInt(1),
					"hint" : {
						"node" : NumberInt(0),
						"method" : "NLJ",
						"isLeftChild" : false
					},
					"mode" : "CHEAPEST"
				},
				{
					"level" : NumberInt(2),
					"hint" : {
						"node" : NumberInt(2),
						"method" : "HJ",
						"isLeftChild" : false
					},
					"mode" : "CHEAPEST"
				}
			]
		}
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign1",
			"as" : "x",
			"localField" : "a",
			"foreignField" : "a",
			"pipeline" : [
				{
					"$project" : {
						"a" : "$d",
						"d" : "$a",
						"c" : 1
					}
				}
			]
		}
	},
	{
		"$unwind" : "$x"
	},
	{
		"$lookup" : {
			"from" : "basic_joins_md_foreign3",
			"as" : "z",
			"localField" : "x.a",
			"foreignField" : "a"
		}
	},
	{
		"$unwind" : "$z"
	}
]
```
### Results
```json
{ "_id" : 0, "a" : 1, "b" : "foo", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "z" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "_id" : 1, "a" : 1, "b" : "bar", "x" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 }, "z" : { "_id" : 0, "a" : 1, "c" : "zoo", "d" : 1 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "z" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 } }
{ "_id" : 2, "a" : 2, "b" : "bar", "x" : { "_id" : 1, "a" : 2, "c" : "blah", "d" : 2 }, "z" : { "_id" : 2, "a" : 2, "c" : "x", "d" : 3 } }
```
### With bottom-up plan enumeration (zig-zag)
usedJoinOptimization: true

```
HASH_JOIN [x.a = z.a]
  |  |
  |  COLLSCAN [test.basic_joins_md_foreign3]
  |  embedAs: "z"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.d = a]
  |  |
  |  COLLSCAN [test.basic_joins_md]
  |  direction: "forward"
  |
  PROJECTION_DEFAULT
  embedAs: "x"
  transformBy: { "_id" : true, "c" : true, "a" : "$d", "d" : "$a" }
  |
  COLLSCAN [test.basic_joins_md_foreign1]
  direction: "forward"
```
