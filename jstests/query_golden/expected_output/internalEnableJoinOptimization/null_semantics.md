## 1. Simple local-foreign field join
### No join opt
### Expected results
```json
{ "_id" : 0, "lf" : { "_id" : 0 } }
{ "_id" : 0, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 1, "key" : 1, "lf" : { "_id" : 1, "key" : 1 } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 3, "key" : { }, "lf" : { "_id" : 3, "key" : { } } }
{ "_id" : 4, "key" : { "foo" : null }, "lf" : { "_id" : 4, "key" : { "foo" : null } } }
{ "_id" : 5, "key" : { "foo" : { } }, "lf" : { "_id" : 5, "key" : { "foo" : { } } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [key = lf.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [lf.key = key]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "lf"
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [lf.key = key]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "lf"
  direction: "forward"
```
## 2. Simple local-foreign field join (nested field)
### No join opt
### Expected results
```json
{ "_id" : 0, "lf" : { "_id" : 0 } }
{ "_id" : 0, "lf" : { "_id" : 1, "key" : 1 } }
{ "_id" : 0, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 0, "lf" : { "_id" : 3, "key" : { } } }
{ "_id" : 0, "lf" : { "_id" : 4, "key" : { "foo" : null } } }
{ "_id" : 1, "key" : 1, "lf" : { "_id" : 0 } }
{ "_id" : 1, "key" : 1, "lf" : { "_id" : 1, "key" : 1 } }
{ "_id" : 1, "key" : 1, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 1, "key" : 1, "lf" : { "_id" : 3, "key" : { } } }
{ "_id" : 1, "key" : 1, "lf" : { "_id" : 4, "key" : { "foo" : null } } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 1, "key" : 1 } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 3, "key" : { } } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 4, "key" : { "foo" : null } } }
{ "_id" : 3, "key" : { }, "lf" : { "_id" : 0 } }
{ "_id" : 3, "key" : { }, "lf" : { "_id" : 1, "key" : 1 } }
{ "_id" : 3, "key" : { }, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 3, "key" : { }, "lf" : { "_id" : 3, "key" : { } } }
{ "_id" : 3, "key" : { }, "lf" : { "_id" : 4, "key" : { "foo" : null } } }
{ "_id" : 4, "key" : { "foo" : null }, "lf" : { "_id" : 0 } }
{ "_id" : 4, "key" : { "foo" : null }, "lf" : { "_id" : 1, "key" : 1 } }
{ "_id" : 4, "key" : { "foo" : null }, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 4, "key" : { "foo" : null }, "lf" : { "_id" : 3, "key" : { } } }
{ "_id" : 4, "key" : { "foo" : null }, "lf" : { "_id" : 4, "key" : { "foo" : null } } }
{ "_id" : 5, "key" : { "foo" : { } }, "lf" : { "_id" : 5, "key" : { "foo" : { } } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [key.foo = lf.key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [lf.key.foo = key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "lf"
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [lf.key.foo = key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "lf"
  direction: "forward"
```
## 3. Correlated sub-pipeline
### No join opt
### Expected results
```json
{ "_id" : 0, "cor" : { "_id" : 0 } }
{ "_id" : 1, "cor" : { "_id" : 1, "key" : 1 }, "key" : 1 }
{ "_id" : 2, "cor" : { "_id" : 2, "key" : null }, "key" : null }
{ "_id" : 3, "cor" : { "_id" : 3, "key" : { } }, "key" : { } }
{ "_id" : 4, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "key" : { "foo" : null } }
{ "_id" : 5, "cor" : { "_id" : 5, "key" : { "foo" : { } } }, "key" : { "foo" : { } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [key $= cor.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "cor"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [cor.key $= key]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "cor"
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [cor.key $= key]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "cor"
  direction: "forward"
```
## 4. Correlated sub-pipeline (nested field)
### No join opt
### Expected results
```json
{ "_id" : 0, "cor" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 1, "key" : 1 } }
{ "_id" : 0, "cor" : { "_id" : 2, "key" : null } }
{ "_id" : 0, "cor" : { "_id" : 3, "key" : { } } }
{ "_id" : 1, "cor" : { "_id" : 0 }, "key" : 1 }
{ "_id" : 1, "cor" : { "_id" : 1, "key" : 1 }, "key" : 1 }
{ "_id" : 1, "cor" : { "_id" : 2, "key" : null }, "key" : 1 }
{ "_id" : 1, "cor" : { "_id" : 3, "key" : { } }, "key" : 1 }
{ "_id" : 2, "cor" : { "_id" : 0 }, "key" : null }
{ "_id" : 2, "cor" : { "_id" : 1, "key" : 1 }, "key" : null }
{ "_id" : 2, "cor" : { "_id" : 2, "key" : null }, "key" : null }
{ "_id" : 2, "cor" : { "_id" : 3, "key" : { } }, "key" : null }
{ "_id" : 3, "cor" : { "_id" : 0 }, "key" : { } }
{ "_id" : 3, "cor" : { "_id" : 1, "key" : 1 }, "key" : { } }
{ "_id" : 3, "cor" : { "_id" : 2, "key" : null }, "key" : { } }
{ "_id" : 3, "cor" : { "_id" : 3, "key" : { } }, "key" : { } }
{ "_id" : 4, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "key" : { "foo" : null } }
{ "_id" : 5, "cor" : { "_id" : 5, "key" : { "foo" : { } } }, "key" : { "foo" : { } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [key.foo $= cor.key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "cor"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [cor.key.foo $= key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "cor"
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [cor.key.foo $= key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "cor"
  direction: "forward"
```
## 5. Implicit cycle (local-foreign)
### No join opt
### Expected results
```json
{ "_id" : 0, "lf" : { "_id" : 0 }, "lf2" : { "_id" : 0 } }
{ "_id" : 0, "lf" : { "_id" : 0 }, "lf2" : { "_id" : 2, "key" : null } }
{ "_id" : 0, "lf" : { "_id" : 2, "key" : null }, "lf2" : { "_id" : 0 } }
{ "_id" : 0, "lf" : { "_id" : 2, "key" : null }, "lf2" : { "_id" : 2, "key" : null } }
{ "_id" : 1, "key" : 1, "lf" : { "_id" : 1, "key" : 1 }, "lf2" : { "_id" : 1, "key" : 1 } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 0 }, "lf2" : { "_id" : 0 } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 0 }, "lf2" : { "_id" : 2, "key" : null } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 2, "key" : null }, "lf2" : { "_id" : 0 } }
{ "_id" : 2, "key" : null, "lf" : { "_id" : 2, "key" : null }, "lf2" : { "_id" : 2, "key" : null } }
{ "_id" : 3, "key" : { }, "lf" : { "_id" : 3, "key" : { } }, "lf2" : { "_id" : 3, "key" : { } } }
{ "_id" : 4, "key" : { "foo" : null }, "lf" : { "_id" : 4, "key" : { "foo" : null } }, "lf2" : { "_id" : 4, "key" : { "foo" : null } } }
{ "_id" : 5, "key" : { "foo" : { } }, "lf" : { "_id" : 5, "key" : { "foo" : { } } }, "lf2" : { "_id" : 5, "key" : { "foo" : { } } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [lf.key = lf2.key,key = lf2.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_third]
  |  embedAs: "lf2"
  |  direction: "forward"
  |
  HASH_JOIN [key = lf.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
HASH_JOIN [lf2.key = lf.key,lf2.key = key]
  |  |
  |  HASH_JOIN [lf.key = key]
  |  |  |
  |  |  COLLSCAN [test.null_semantics_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_third]
  embedAs: "lf2"
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
HASH_JOIN [key = lf.key,key = lf2.key]
  |  |
  |  HASH_JOIN [lf.key = lf2.key]
  |  |  |
  |  |  COLLSCAN [test.null_semantics_md_third]
  |  |  embedAs: "lf2"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
## 6. Implicit cycle (mixed)
### No join opt
### Expected results
```json
{ "_id" : 0, "cor" : { "_id" : 0 }, "lf" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 1, "key" : 1 }, "lf" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 2, "key" : null }, "lf" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 3, "key" : { } }, "lf" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 2, "cor" : { "_id" : 0 }, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "cor" : { "_id" : 1, "key" : 1 }, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "cor" : { "_id" : 2, "key" : null }, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "cor" : { "_id" : 3, "key" : { } }, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "key" : null, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 3, "cor" : { "_id" : 5, "key" : { "foo" : { } } }, "key" : { }, "lf" : { "_id" : 3, "key" : { } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [lf.key $= cor.key.foo,key = cor.key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md_third]
  |  embedAs: "cor"
  |  direction: "forward"
  |
  HASH_JOIN [key = lf.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
HASH_JOIN [cor.key.foo $= lf.key,cor.key.foo = key]
  |  |
  |  HASH_JOIN [lf.key = key]
  |  |  |
  |  |  COLLSCAN [test.null_semantics_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_third]
  embedAs: "cor"
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
HASH_JOIN [key = lf.key,key = cor.key.foo]
  |  |
  |  HASH_JOIN [lf.key $= cor.key.foo]
  |  |  |
  |  |  COLLSCAN [test.null_semantics_md_third]
  |  |  embedAs: "cor"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
## 7. Implicit cycle (correlated)
### No join opt
### Expected results
```json
{ "_id" : 0, "cor" : { "_id" : 0 }, "cor2" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 0 }, "cor2" : { "_id" : 1, "key" : 1 } }
{ "_id" : 0, "cor" : { "_id" : 0 }, "cor2" : { "_id" : 2, "key" : null } }
{ "_id" : 0, "cor" : { "_id" : 0 }, "cor2" : { "_id" : 3, "key" : { } } }
{ "_id" : 1, "cor" : { "_id" : 1, "key" : 1 }, "cor2" : { "_id" : 0 }, "key" : 1 }
{ "_id" : 1, "cor" : { "_id" : 1, "key" : 1 }, "cor2" : { "_id" : 1, "key" : 1 }, "key" : 1 }
{ "_id" : 1, "cor" : { "_id" : 1, "key" : 1 }, "cor2" : { "_id" : 2, "key" : null }, "key" : 1 }
{ "_id" : 1, "cor" : { "_id" : 1, "key" : 1 }, "cor2" : { "_id" : 3, "key" : { } }, "key" : 1 }
{ "_id" : 2, "cor" : { "_id" : 2, "key" : null }, "cor2" : { "_id" : 0 }, "key" : null }
{ "_id" : 2, "cor" : { "_id" : 2, "key" : null }, "cor2" : { "_id" : 1, "key" : 1 }, "key" : null }
{ "_id" : 2, "cor" : { "_id" : 2, "key" : null }, "cor2" : { "_id" : 2, "key" : null }, "key" : null }
{ "_id" : 2, "cor" : { "_id" : 2, "key" : null }, "cor2" : { "_id" : 3, "key" : { } }, "key" : null }
{ "_id" : 3, "cor" : { "_id" : 3, "key" : { } }, "cor2" : { "_id" : 0 }, "key" : { } }
{ "_id" : 3, "cor" : { "_id" : 3, "key" : { } }, "cor2" : { "_id" : 1, "key" : 1 }, "key" : { } }
{ "_id" : 3, "cor" : { "_id" : 3, "key" : { } }, "cor2" : { "_id" : 2, "key" : null }, "key" : { } }
{ "_id" : 3, "cor" : { "_id" : 3, "key" : { } }, "cor2" : { "_id" : 3, "key" : { } }, "key" : { } }
{ "_id" : 4, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "cor2" : { "_id" : 0 }, "key" : { "foo" : null } }
{ "_id" : 4, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "cor2" : { "_id" : 1, "key" : 1 }, "key" : { "foo" : null } }
{ "_id" : 4, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "cor2" : { "_id" : 2, "key" : null }, "key" : { "foo" : null } }
{ "_id" : 4, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "cor2" : { "_id" : 3, "key" : { } }, "key" : { "foo" : null } }
{ "_id" : 5, "cor" : { "_id" : 5, "key" : { "foo" : { } } }, "cor2" : { "_id" : 0 }, "key" : { "foo" : { } } }
{ "_id" : 5, "cor" : { "_id" : 5, "key" : { "foo" : { } } }, "cor2" : { "_id" : 1, "key" : 1 }, "key" : { "foo" : { } } }
{ "_id" : 5, "cor" : { "_id" : 5, "key" : { "foo" : { } } }, "cor2" : { "_id" : 2, "key" : null }, "key" : { "foo" : { } } }
{ "_id" : 5, "cor" : { "_id" : 5, "key" : { "foo" : { } } }, "cor2" : { "_id" : 3, "key" : { } }, "key" : { "foo" : { } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [cor.foo $= cor2.key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "cor2"
  |  direction: "forward"
  |
  HASH_JOIN [key $= cor.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_third]
  |  embedAs: "cor"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [cor.foo $= cor2.key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "cor2"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [cor.key $= key]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_third]
  embedAs: "cor"
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
NESTED_LOOP_JOIN [cor.key $= key]
  |  |
  |  COLLSCAN [test.null_semantics_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [cor.foo $= cor2.key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "cor2"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_third]
  embedAs: "cor"
  direction: "forward"
```
## 8. Implicit cycle (mixed) + indexes
### No join opt
### Expected results
```json
{ "_id" : 0, "cor" : { "_id" : 0 }, "lf" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 1, "key" : 1 }, "lf" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 2, "key" : null }, "lf" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 3, "key" : { } }, "lf" : { "_id" : 0 } }
{ "_id" : 0, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 2, "cor" : { "_id" : 0 }, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "cor" : { "_id" : 1, "key" : 1 }, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "cor" : { "_id" : 2, "key" : null }, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "cor" : { "_id" : 3, "key" : { } }, "key" : null, "lf" : { "_id" : 0 } }
{ "_id" : 2, "cor" : { "_id" : 4, "key" : { "foo" : null } }, "key" : null, "lf" : { "_id" : 2, "key" : null } }
{ "_id" : 3, "cor" : { "_id" : 5, "key" : { "foo" : { } } }, "key" : { }, "lf" : { "_id" : 3, "key" : { } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [lf.key $= cor.key.foo,key = cor.key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md_third]
  |  embedAs: "cor"
  |  direction: "forward"
  |
  HASH_JOIN [key = lf.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
INDEXED_NESTED_LOOP_JOIN [key = lf.key,cor.key.foo $= lf.key]
probePredicates: [ "key = key" ]
  |  |
  |  FETCH [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  |
  |  INDEX_PROBE [test.null_semantics_md_other]
  |  keyPattern: { "key" : 1 }
  |  indexName: "key_1"
  |  isMultiKey: false
  |  isUnique: false
  |  isSparse: false
  |  isPartial: false
  |
  NESTED_LOOP_JOIN [key = cor.key.foo]
  |  |
  |  COLLSCAN [test.null_semantics_md_third]
  |  embedAs: "cor"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
HASH_JOIN [key = lf.key,key = cor.key.foo]
  |  |
  |  HASH_JOIN [lf.key $= cor.key.foo]
  |  |  |
  |  |  COLLSCAN [test.null_semantics_md_third]
  |  |  embedAs: "cor"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "lf"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
## 9. Large implicit cycle (5 nodes)
### No join opt
### Expected results
```json
{ "_id" : 0, "c1" : { "_id" : 0 }, "c2" : { "_id" : 0 }, "c3" : { "_id" : 0 }, "c4" : { "_id" : 0 } }
{ "_id" : 1, "c1" : { "_id" : 1, "key" : 1 }, "c2" : { "_id" : 1, "key" : 1 }, "c3" : { "_id" : 1, "key" : 1 }, "c4" : { "_id" : 1, "key" : 1 }, "key" : 1 }
{ "_id" : 2, "c1" : { "_id" : 2, "key" : null }, "c2" : { "_id" : 2, "key" : null }, "c3" : { "_id" : 2, "key" : null }, "c4" : { "_id" : 2, "key" : null }, "key" : null }
{ "_id" : 3, "c1" : { "_id" : 3, "key" : { } }, "c2" : { "_id" : 3, "key" : { } }, "c3" : { "_id" : 3, "key" : { } }, "c4" : { "_id" : 3, "key" : { } }, "key" : { } }
{ "_id" : 4, "c1" : { "_id" : 4, "key" : { "foo" : null } }, "c2" : { "_id" : 4, "key" : { "foo" : null } }, "c3" : { "_id" : 4, "key" : { "foo" : null } }, "c4" : { "_id" : 4, "key" : { "foo" : null } }, "key" : { "foo" : null } }
{ "_id" : 5, "c1" : { "_id" : 5, "key" : { "foo" : { } } }, "c2" : { "_id" : 5, "key" : { "foo" : { } } }, "c3" : { "_id" : 5, "key" : { "foo" : { } } }, "c4" : { "_id" : 5, "key" : { "foo" : { } } }, "key" : { "foo" : { } } }
```
### internalJoinReorderMode = bottomUp, joinPlanTreeShape = zigZag
usedJoinOptimization: true

```
HASH_JOIN [c3.key $= c4.key,key = c4.key,c1.key = c4.key,c2.key = c4.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_fifth]
  |  embedAs: "c4"
  |  direction: "forward"
  |
  HASH_JOIN [c2.key $= c3.key,key = c3.key,c1.key = c3.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_fourth]
  |  embedAs: "c3"
  |  direction: "forward"
  |
  HASH_JOIN [c1.key $= c2.key,key = c2.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_third]
  |  embedAs: "c2"
  |  direction: "forward"
  |
  HASH_JOIN [key $= c1.key]
  |  |
  |  COLLSCAN [test.null_semantics_md_other]
  |  embedAs: "c1"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md]
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 42
usedJoinOptimization: true

```
HASH_JOIN [c1.key $= key,c1.key $= c2.key,c1.key = c3.key,c1.key = c4.key]
  |  |
  |  HASH_JOIN [c4.key $= c3.key,c4.key = key,c4.key = c2.key]
  |  |  |
  |  |  HASH_JOIN [c3.key $= c2.key,c3.key = key]
  |  |  |  |
  |  |  |  NESTED_LOOP_JOIN [c2.key = key]
  |  |  |  |  |
  |  |  |  |  COLLSCAN [test.null_semantics_md]
  |  |  |  |  direction: "forward"
  |  |  |  |
  |  |  |  COLLSCAN [test.null_semantics_md_third]
  |  |  |  embedAs: "c2"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.null_semantics_md_fourth]
  |  |  embedAs: "c3"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.null_semantics_md_fifth]
  |  embedAs: "c4"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "c1"
  direction: "forward"
```
### internalJoinReorderMode = random, internalRandomJoinOrderSeed = 64
usedJoinOptimization: true

```
HASH_JOIN [c1.key $= key,c1.key $= c2.key,c1.key = c3.key,c1.key = c4.key]
  |  |
  |  HASH_JOIN [c2.key $= c3.key,c2.key = key,c2.key = c4.key]
  |  |  |
  |  |  HASH_JOIN [key = c3.key,key = c4.key]
  |  |  |  |
  |  |  |  HASH_JOIN [c4.key $= c3.key]
  |  |  |  |  |
  |  |  |  |  COLLSCAN [test.null_semantics_md_fourth]
  |  |  |  |  embedAs: "c3"
  |  |  |  |  direction: "forward"
  |  |  |  |
  |  |  |  COLLSCAN [test.null_semantics_md_fifth]
  |  |  |  embedAs: "c4"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.null_semantics_md]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.null_semantics_md_third]
  |  embedAs: "c2"
  |  direction: "forward"
  |
  COLLSCAN [test.null_semantics_md_other]
  embedAs: "c1"
  direction: "forward"
```
