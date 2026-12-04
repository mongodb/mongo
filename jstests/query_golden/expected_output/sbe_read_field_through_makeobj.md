## 1. Only fields of the lookup result are read
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "sbe_read_field_through_makeobj_md_foreign",
			"localField" : "key",
			"foreignField" : "key",
			"as" : "joined"
		}
	},
	{
		"$project" : {
			"_id" : 0,
			"kept" : "$kept",
			"matches" : "$joined"
		}
	}
]
```
### Options
```json
{ "allowDiskUse" : false }
```
### Without blueprint rewrites
Results:
```text
{ "kept" : "present", "matches" : [ { "_id" : 0, "key" : 1 } ] }
{ "kept" : null, "matches" : [ ] }
{ "matches" : [ ] }
```
SBE stages:
```text
[5] project [s21 = newBsonObj("kept", s20, "matches", s19)]
[4] project [s19 = getField(s18, "joined"), s20 = getField(s18, "kept")]
[4] project [s18 = makeObj(MakeObjSpec([joined = Set(0)], Open, NewObj, 0), s6, s17)]
[4] nlj inner [s6] [s12]
    left
        [4] project [s12 = arrayToSet(
            if (isArray(s4) ?: false)
            then
                if isArrayEmpty(s4)
                then [null]
                else s4

            else newArray((s4 ?: null))
       )]
        [2] project [s6 = makeBsonObj(MakeObjSpec([kept, key], Closed, RetNothing, 0), s1)]
        [1] scan generic [s1 = record, s2 = recordId] [s3 = kept, s4 = key] @"UUID"
    right
        [4] limit 1ll
        [4] union [s17]
            branch0 [s15]
                [4] project [s15 = getElement(s14, 0)]
                [4] group [] [] [s14 = addToArrayCapped(s7, 104857600)] spillSlots[s13] mergingExprs[aggConcatArraysCapped(s13, 104857600)]
                [4] filter {traverseF((s11 ?: null), lambda(l5.0) { isMember(move(l5.0), s12) }, true)}
                [3] scan generic [s7 = record, s8 = recordId] [s9 = joined, s10 = kept, s11 = key] @"UUID"
            branch1 [s16]
                [4] project [s16 = []]
                [4] coscan 1
```
### With blueprint rewrites
Results:
```text
{ "kept" : "present", "matches" : [ { "_id" : 0, "key" : 1 } ] }
{ "kept" : null, "matches" : [ ] }
{ "matches" : [ ] }
```
SBE stages:
```text
[5] project [s21 = newBsonObj("kept", s20, "matches", s19)]
[4] project [s19 = s17, s20 = getField(s6, "kept")]
[4] nlj inner [s6] [s12]
    left
        [4] project [s12 = arrayToSet(
            if (isArray(s4) ?: false)
            then
                if isArrayEmpty(s4)
                then [null]
                else s4

            else newArray((s4 ?: null))
       )]
        [2] project [s6 = makeBsonObj(MakeObjSpec([kept, key], Closed, RetNothing, 0), s1)]
        [1] scan generic [s1 = record, s2 = recordId] [s4 = key] @"UUID"
    right
        [4] limit 1ll
        [4] union [s17]
            branch0 [s15]
                [4] project [s15 = getElement(s14, 0)]
                [4] group [] [] [s14 = addToArrayCapped(s7, 104857600)] spillSlots[s13] mergingExprs[aggConcatArraysCapped(s13, 104857600)]
                [4] filter {traverseF((s11 ?: null), lambda(l5.0) { isMember(move(l5.0), s12) }, true)}
                [3] scan generic [s7 = record, s8 = recordId] [s11 = key] @"UUID"
            branch1 [s16]
                [4] project [s16 = []]
                [4] coscan 1
```

## 2. The whole lookup result is also read
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "sbe_read_field_through_makeobj_md_foreign",
			"localField" : "key",
			"foreignField" : "key",
			"as" : "joined"
		}
	},
	{
		"$project" : {
			"_id" : 0,
			"doc" : "$$ROOT",
			"matches" : "$joined"
		}
	}
]
```
### Options
```json
{ "allowDiskUse" : false }
```
### Without blueprint rewrites
Results:
```text
{ "doc" : { "_id" : 0, "joined" : [ { "_id" : 0, "key" : 1 } ], "kept" : "present", "key" : 1 }, "matches" : [ { "_id" : 0, "key" : 1 } ] }
{ "doc" : { "_id" : 1, "joined" : [ ], "kept" : null, "key" : 2 }, "matches" : [ ] }
{ "doc" : { "_id" : 2, "joined" : [ ], "key" : 3 }, "matches" : [ ] }
```
SBE stages:
```text
[4] project [s17 = makeBsonObj(MakeObjSpec([doc = Add(0), matches = Add(1)], Closed, NewObj, 0), s15, s15, s16)]
[3] project [s16 = getField(s15, "joined")]
[3] project [s15 = makeObj(MakeObjSpec([joined = Set(0)], Open, NewObj, 0), s1, s14)]
[3] nlj inner [s1] [s9]
    left
        [3] project [s9 = arrayToSet(
            if (isArray(s4) ?: false)
            then
                if isArrayEmpty(s4)
                then [null]
                else s4

            else newArray((s4 ?: null))
       )]
        [1] scan generic [s1 = record, s2 = recordId] [s3 = joined, s4 = key] @"UUID"
    right
        [3] limit 1ll
        [3] union [s14]
            branch0 [s12]
                [3] project [s12 = getElement(s11, 0)]
                [3] group [] [] [s11 = addToArrayCapped(s5, 104857600)] spillSlots[s10] mergingExprs[aggConcatArraysCapped(s10, 104857600)]
                [3] filter {traverseF((s8 ?: null), lambda(l5.0) { isMember(move(l5.0), s9) }, true)}
                [2] scan generic [s5 = record, s6 = recordId] [s7 = joined, s8 = key] @"UUID"
            branch1 [s13]
                [3] project [s13 = []]
                [3] coscan 1
```
### With blueprint rewrites
Results:
```text
{ "doc" : { "_id" : 0, "joined" : [ { "_id" : 0, "key" : 1 } ], "kept" : "present", "key" : 1 }, "matches" : [ { "_id" : 0, "key" : 1 } ] }
{ "doc" : { "_id" : 1, "joined" : [ ], "kept" : null, "key" : 2 }, "matches" : [ ] }
{ "doc" : { "_id" : 2, "joined" : [ ], "key" : 3 }, "matches" : [ ] }
```
SBE stages:
```text
[4] project [s17 = makeBsonObj(MakeObjSpec([doc = Add(0), matches = Add(1)], Closed, NewObj, 0), s15, s15, s16)]
[3] project [s16 = s14]
[3] project [s15 = makeObj(MakeObjSpec([joined = Set(0)], Open, NewObj, 0), s1, s14)]
[3] nlj inner [s1] [s9]
    left
        [3] project [s9 = arrayToSet(
            if (isArray(s4) ?: false)
            then
                if isArrayEmpty(s4)
                then [null]
                else s4

            else newArray((s4 ?: null))
       )]
        [1] scan generic [s1 = record, s2 = recordId] [s4 = key] @"UUID"
    right
        [3] limit 1ll
        [3] union [s14]
            branch0 [s12]
                [3] project [s12 = getElement(s11, 0)]
                [3] group [] [] [s11 = addToArrayCapped(s5, 104857600)] spillSlots[s10] mergingExprs[aggConcatArraysCapped(s10, 104857600)]
                [3] filter {traverseF((s8 ?: null), lambda(l5.0) { isMember(move(l5.0), s9) }, true)}
                [2] scan generic [s5 = record, s6 = recordId] [s8 = key] @"UUID"
            branch1 [s13]
                [3] project [s13 = []]
                [3] coscan 1
```

## 3. A field and the whole BSON projection result are read
### Pipeline
```json
[
	{
		"$project" : {
			"key" : 1,
			"kept" : 1
		}
	},
	{
		"$replaceWith" : {
			"kept" : "$kept",
			"doc" : "$$ROOT"
		}
	}
]
```
### Options
```json
{ "allowDiskUse" : false }
```
### Without blueprint rewrites
Results:
```text
{ "doc" : { "_id" : 0, "kept" : "present", "key" : 1 }, "kept" : "present" }
{ "doc" : { "_id" : 1, "kept" : null, "key" : 2 }, "kept" : null }
{ "doc" : { "_id" : 2, "key" : 3 } }
```
SBE stages:
```text
[3] project [s4 =
    let [
        l2.0 = (newObj("kept", getField(s3, "kept"), "doc", s3) ?: null)
    ]
    in
        if isObject(l2.0)
        then makeOwn(move(l2.0))
        else fail(8105800, "Expression in $replaceRoot/$replaceWith must evaluate to an object")
]
[2] project [s3 = makeBsonObj(MakeObjSpec([_id, key, kept], Closed, RetNothing, 0), s1)]
[1] scan generic [s1 = record, s2 = recordId] @"UUID"
```
### With blueprint rewrites
Results:
```text
{ "doc" : { "_id" : 0, "kept" : "present", "key" : 1 }, "kept" : "present" }
{ "doc" : { "_id" : 1, "kept" : null, "key" : 2 }, "kept" : null }
{ "doc" : { "_id" : 2, "key" : 3 } }
```
SBE stages:
```text
[3] project [s4 =
    let [
        l2.0 = (newObj("kept", getField(s1, "kept"), "doc", s3) ?: null)
    ]
    in
        if isObject(l2.0)
        then makeOwn(move(l2.0))
        else fail(8105800, "Expression in $replaceRoot/$replaceWith must evaluate to an object")
]
[2] project [s3 = makeBsonObj(MakeObjSpec([_id, key, kept], Closed, RetNothing, 0), s1)]
[1] scan generic [s1 = record, s2 = recordId] @"UUID"
```
