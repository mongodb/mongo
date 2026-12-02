## 1. NestedLoopJoin followed by a field-only projection
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "sbe_lookup_slot_output_md_foreign",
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
### Results
```text
{ "kept" : "present", "matches" : [ { "_id" : 0, "key" : 1 } ] }
{ "kept" : null, "matches" : [ ] }
{ "matches" : [ ] }
```
### SBE stages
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

## 2. HashJoin followed by a field-only projection
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "sbe_lookup_slot_output_md_foreign",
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
{ "allowDiskUse" : true }
```
### Results
```text
{ "kept" : "present", "matches" : [ { "_id" : 0, "key" : 1 } ] }
{ "kept" : null, "matches" : [ ] }
{ "matches" : [ ] }
```
### SBE stages
```text
[5] project [s19 = newBsonObj("kept", s18, "matches", s17)]
[4] project [s17 = getField(s16, "joined"), s18 = getField(s16, "kept")]
[4] project [s16 = makeObj(MakeObjSpec([joined = Set(0)], Open, NewObj, 0), s6, s15)]
[4] project [s15 = (s14 ?: [])]
[4] hash_lookup [s14 = addToArray(s7)]
    outer s12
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
    inner s13 s7
        [4] project [s13 = arrayToSet(
            let [
                l3.0 = (s11 ?: null)
            ]
            in
                if isArray(l3.0)
                then concatArrays(l3.0, newArray(l3.0))
                else newArray(move(l3.0))
       )]
        [3] scan generic [s7 = record, s8 = recordId] [s9 = joined, s10 = kept, s11 = key] @"UUID"
```

## 3. IndexedLoopJoin followed by a field-only projection
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "sbe_lookup_slot_output_md_foreign",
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
### Results
```text
{ "kept" : "present", "matches" : [ { "_id" : 0, "key" : 1 } ] }
{ "kept" : null, "matches" : [ ] }
{ "matches" : [ ] }
```
### SBE stages
```text
[6] project [s31 = newBsonObj("kept", s30, "matches", s29)]
[5] project [s29 = getField(s28, "joined"), s30 = getField(s28, "kept")]
[5] project [s28 = makeObj(MakeObjSpec([joined = Set(0)], Open, NewObj, 0), s6, s27)]
[5] nlj inner [s6] [s19]
    left
        [5] project [s19 = arrayToSet(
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
        [5] limit 1ll
        [5] union [s27]
            branch0 [s25]
                [5] project [s25 = getElement(s24, 0)]
                [5] group [] [] [s24 = addToArrayCapped(s14, 104857600)] spillSlots[s23] mergingExprs[aggConcatArraysCapped(s23, 104857600)]
                [5] filter {traverseF((s18 ?: null), lambda(l9.0) { isMember(move(l9.0), s19) }, true)}
                [5] nlj inner [] [s7, s8]
                    left
                        [5] project [s7 = ks(1ll, 0, s21, 1ll), s8 = ks(1ll, 0, s21, 2ll)]
                        [5] unwind s21 = outField, s22 = outIndex, s20 = inField _preserveNullAndEmptyArrays
                        [5] project [s20 =
                            if traverseF(s19, lambda(l7.0) { isArray(move(l7.0)) }, false)
                            then arrayToSet(concatArrays(s19, traverseP(s19, lambda(l8.0) {
                                if isArray(l8.0)
                                then (getElement(move(l8.0), 0) ?: undefined)
                                else move(l8.0)
                            }, 1)))
                            else s19
                       ]
                        [5] coscan 1
                    right
                        [4] fetch s9 = seek, s14 = result, s15 = recordId, s12 = inSnapshotId, s10 = inIndexIdent, s11 = inIndexKey, s13 = inIndexKeyPattern [s16 = joined, s17 = kept, s18 = key] @"UUID"
                        [3] ixseek seekKeyLow = s7 seekKeyHigh = s8 [s11 = indexKey, s9 = recordId, s12 = snapshotId, s10 = indexIdent] [] @"UUID" @"key_1" forward
            branch1 [s26]
                [5] project [s26 = []]
                [5] coscan 1
```

## 4. Nested-loop lookup followed by addFields
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "sbe_lookup_slot_output_md_foreign",
			"localField" : "key",
			"foreignField" : "key",
			"as" : "joined"
		}
	},
	{
		"$addFields" : {
			"copied" : "$joined"
		}
	}
]
```
### Options
```json
{ "allowDiskUse" : false }
```
### Results
```text
{ "_id" : 0, "copied" : [ { "_id" : 0, "key" : 1 } ], "joined" : [ { "_id" : 0, "key" : 1 } ], "kept" : "present", "key" : 1 }
{ "_id" : 1, "copied" : [ ], "joined" : [ ], "kept" : null, "key" : 2 }
{ "_id" : 2, "copied" : [ ], "joined" : [ ], "key" : 3 }
```
### SBE stages
```text
[4] project [s17 = makeBsonObj(MakeObjSpec([copied = Set(0)], Open, NewObj, 0), s15, s16)]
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

## 5. The whole lookup result is read
### Pipeline
```json
[
	{
		"$lookup" : {
			"from" : "sbe_lookup_slot_output_md_foreign",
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
### Results
```text
{ "doc" : { "_id" : 0, "joined" : [ { "_id" : 0, "key" : 1 } ], "kept" : "present", "key" : 1 }, "matches" : [ { "_id" : 0, "key" : 1 } ] }
{ "doc" : { "_id" : 1, "joined" : [ ], "kept" : null, "key" : 2 }, "matches" : [ ] }
{ "doc" : { "_id" : 2, "joined" : [ ], "key" : 3 }, "matches" : [ ] }
```
### SBE stages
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
