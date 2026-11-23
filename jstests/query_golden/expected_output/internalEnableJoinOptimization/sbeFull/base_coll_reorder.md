## 1. 3-Node graph, base node fully connected
### No join opt
### Random reordering with seed 0
`"HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 1
`"HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 2
`"HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [y.b = b]
  |  |
  |  HASH_JOIN [x.a = a]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 3
`"HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( NLJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [y.b = b]
  |  |
  |  NESTED_LOOP_JOIN [x.a = a]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 5
`"HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  NESTED_LOOP_JOIN [y.b = b]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 6
`"HJ( _ = ( NLJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 8
`"HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( NLJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  NESTED_LOOP_JOIN [b = y.b]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 10
`"HJ( _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [y.b = b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 11
`"NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```

## 2. 3-Node graph, base node connected to one node
### No join opt
### Random reordering with seed 0
`"HJ( _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  HASH_JOIN [x.b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 1
`"HJ( _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [x.b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 2
`"NLJ( _ = ( NLJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [x.b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 3
`"HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [a = x.a]
  |  |
  |  NESTED_LOOP_JOIN [y.b = x.b]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 4
`"NLJ( _ = ( NLJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 6
`"HJ( _ = ( NLJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 8
`"HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [y.b = x.b]
  |  |
  |  HASH_JOIN [a = x.a]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 9
`"NLJ( _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [y.b = x.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 10
`"HJ( _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [x.a = a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [y.b = x.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 11
`"HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [x.b = y.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [a = x.a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```

## 3. 3-Node graph + potentially inferred edge
### No join opt
### Random reordering with seed 0
`"HJ( _ = ( HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [base = x.base,y.base = x.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.base = base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 1
`"HJ( _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [base = y.base,x.base = y.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [x.base = base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 2
`"HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [y.base = base,y.base = x.base]
  |  |
  |  HASH_JOIN [x.base = base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 3
`"HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [base = x.base,base = y.base]
  |  |
  |  NESTED_LOOP_JOIN [y.base = x.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 4
`"NLJ( _ = ( NLJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [x.base = base,y.base = base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [x.base = y.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 5
`"HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( NLJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [base = x.base,base = y.base]
  |  |
  |  NESTED_LOOP_JOIN [x.base = y.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 6
`"NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [base = x.base,y.base = x.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [base = y.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 7
`"HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [base = x.base,y.base = x.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [base = y.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 8
`"HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( NLJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  HASH_JOIN [x.base = base,x.base = y.base]
  |  |
  |  NESTED_LOOP_JOIN [base = y.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 9
`"NLJ( _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [x.base = base,y.base = base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [y.base = x.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 11
`"NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [base = y.base,x.base = y.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  HASH_JOIN [base = x.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```

## 4. 3-Node graph + intermediate exclusion projection & rename
### No join opt
### Random reordering with seed 0
`"HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
HASH_JOIN [m = x.x]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "x" : "$a", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  direction: "forward"
  |
  HASH_JOIN [z = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  direction: "forward"
  |
  PROJECTION_DEFAULT
  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 1
`"HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
HASH_JOIN [z = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  direction: "forward"
  |
  HASH_JOIN [m = x.x]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "x" : "$a", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  direction: "forward"
  |
  PROJECTION_DEFAULT
  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 2
`"HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
HASH_JOIN [y.b = z]
  |  |
  |  HASH_JOIN [x.x = m]
  |  |  |
  |  |  PROJECTION_DEFAULT
  |  |  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "x" : "$a", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "y"
  transformBy: { "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  direction: "forward"
```
### Random reordering with seed 3
`"HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( NLJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
HASH_JOIN [y.b = z]
  |  |
  |  NESTED_LOOP_JOIN [x.x = m]
  |  |  |
  |  |  PROJECTION_DEFAULT
  |  |  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "x" : "$a", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "y"
  transformBy: { "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  direction: "forward"
```
### Random reordering with seed 5
`"HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
HASH_JOIN [x.x = m]
  |  |
  |  NESTED_LOOP_JOIN [y.b = z]
  |  |  |
  |  |  PROJECTION_DEFAULT
  |  |  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  direction: "forward"
  |
  PROJECTION_DEFAULT
  embedAs: "x"
  transformBy: { "x" : "$a", "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  direction: "forward"
```
### Random reordering with seed 6
`"HJ( _ = ( NLJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
HASH_JOIN [m = x.x]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "x" : "$a", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [z = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  direction: "forward"
  |
  PROJECTION_DEFAULT
  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```
### Random reordering with seed 8
`"HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( NLJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ) )"`
```
HASH_JOIN [x.x = m]
  |  |
  |  NESTED_LOOP_JOIN [z = y.b]
  |  |  |
  |  |  PROJECTION_SIMPLE
  |  |  embedAs: "y"
  |  |  transformBy: { "_id" : false }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  direction: "forward"
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  PROJECTION_DEFAULT
  embedAs: "x"
  transformBy: { "x" : "$a", "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  direction: "forward"
```
### Random reordering with seed 10
`"HJ( _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
HASH_JOIN [m = x.x]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "x" : "$a", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [y.b = z]
  |  |
  |  PROJECTION_DEFAULT
  |  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |
  PROJECTION_SIMPLE
  embedAs: "y"
  transformBy: { "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  direction: "forward"
```
### Random reordering with seed 11
`"NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
NESTED_LOOP_JOIN [z = y.b]
  |  |
  |  PROJECTION_SIMPLE
  |  embedAs: "y"
  |  transformBy: { "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  direction: "forward"
  |
  HASH_JOIN [m = x.x]
  |  |
  |  PROJECTION_DEFAULT
  |  embedAs: "x"
  |  transformBy: { "x" : "$a", "_id" : false }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  direction: "forward"
  |
  PROJECTION_DEFAULT
  transformBy: { "m" : "$a", "z" : "$b", "_id" : false }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
```

## 5. 4-Node graph + potentially inferred edges & filters
### No join opt
### Random reordering with seed 0
`"NLJ( _ = ( HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), z = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [base = x.base,y.base = x.base,z.base = x.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [y.base = z.base,base = z.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "z"
  |  direction: "forward"
  |  filter: { "base" : { "$gt" : 3 } }
  |
  HASH_JOIN [base = y.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
  filter: { "b" : { "$eq" : 3 } }
```
### Random reordering with seed 1
`"HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( NLJ( _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), z = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  HASH_JOIN [y.base = base,y.base = z.base,y.base = x.base]
  |  |
  |  NESTED_LOOP_JOIN [base = z.base,x.base = z.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  embedAs: "z"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$gt" : 3 } }
  |  |
  |  HASH_JOIN [x.base = base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 2
`"NLJ( _ = ( HJ( z = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [base = x.base,y.base = x.base,z.base = x.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [z.base = y.base,z.base = base]
  |  |
  |  HASH_JOIN [y.base = base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  embedAs: "z"
  direction: "forward"
  filter: { "base" : { "$gt" : 3 } }
```
### Random reordering with seed 3
`"HJ( z = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  HASH_JOIN [z.base = y.base,z.base = base,z.base = x.base]
  |  |
  |  HASH_JOIN [base = x.base,y.base = x.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  HASH_JOIN [base = y.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : 3 } }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  embedAs: "z"
  direction: "forward"
  filter: { "base" : { "$gt" : 3 } }
```
### Random reordering with seed 4
`"NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ) ) ), z = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [y.base = z.base,base = z.base,x.base = z.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "z"
  |  direction: "forward"
  |  filter: { "base" : { "$gt" : 3 } }
  |
  HASH_JOIN [base = x.base,base = y.base]
  |  |
  |  NESTED_LOOP_JOIN [y.base = x.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
  filter: { "b" : { "$eq" : 3 } }
```
### Random reordering with seed 5
`"HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), z = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  HASH_JOIN [y.base = base,y.base = z.base,y.base = x.base]
  |  |
  |  HASH_JOIN [base = x.base,base = z.base]
  |  |  |
  |  |  HASH_JOIN [x.base = z.base]
  |  |  |  |
  |  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  |  embedAs: "z"
  |  |  |  direction: "forward"
  |  |  |  filter: { "base" : { "$gt" : 3 } }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "x"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : 3 } }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "y"
  direction: "forward"
```
### Random reordering with seed 6
`"HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( z = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  HASH_JOIN [base = x.base,base = y.base,base = z.base]
  |  |
  |  HASH_JOIN [z.base = y.base,z.base = x.base]
  |  |  |
  |  |  NESTED_LOOP_JOIN [y.base = x.base]
  |  |  |  |
  |  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  |  embedAs: "x"
  |  |  |  direction: "forward"
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "z"
  |  direction: "forward"
  |  filter: { "base" : { "$gt" : 3 } }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
  filter: { "b" : { "$eq" : 3 } }
```
### Random reordering with seed 7
`"NLJ( _ = ( HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( HJ( z = ( COLLSCAN [test.base_coll_reorder_md_base] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [x.base = base,y.base = base,z.base = base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : 3 } }
  |
  HASH_JOIN [x.base = y.base,x.base = z.base]
  |  |
  |  HASH_JOIN [z.base = y.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "z"
  |  direction: "forward"
  |  filter: { "base" : { "$gt" : 3 } }
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 8
`"NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), z = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ), x = ( COLLSCAN [test.base_coll_reorder_md_a] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [base = x.base,y.base = x.base,z.base = x.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  HASH_JOIN [base = y.base,base = z.base]
  |  |
  |  HASH_JOIN [y.base = z.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  embedAs: "z"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$gt" : 3 } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
  filter: { "b" : { "$eq" : 3 } }
```
### Random reordering with seed 9
`"HJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( HJ( _ = ( NLJ( y = ( COLLSCAN [test.base_coll_reorder_md_b] ), z = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  HASH_JOIN [x.base = base,x.base = y.base,x.base = z.base]
  |  |
  |  HASH_JOIN [y.base = base,z.base = base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |
  |  NESTED_LOOP_JOIN [y.base = z.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  embedAs: "z"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$gt" : 3 } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "y"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_a]
  embedAs: "x"
  direction: "forward"
```
### Random reordering with seed 10
`"HJ( z = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( _ = ( NLJ( x = ( COLLSCAN [test.base_coll_reorder_md_a] ), y = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "x" : { "_id" : false }, "y" : { "_id" : false }, "z" : { "_id" : false } }
  |
  HASH_JOIN [z.base = y.base,z.base = base,z.base = x.base]
  |  |
  |  HASH_JOIN [x.base = base,y.base = base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |
  |  NESTED_LOOP_JOIN [x.base = y.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "y"
  |  |  direction: "forward"
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "x"
  |  direction: "forward"
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  embedAs: "z"
  direction: "forward"
  filter: { "base" : { "$gt" : 3 } }
```

## 6. 5-Node graph + filters
### No join opt
### Random reordering with seed 0
`"NLJ( _ = ( HJ( _ = ( HJ( _ = ( HJ( ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [b = bbb.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "bbb"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |
  HASH_JOIN [aaa.base = ccc.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "ccc"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
  |
  HASH_JOIN [a = aaa.a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "aaa"
  |  direction: "forward"
  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |
  HASH_JOIN [ddd.base = base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : 3 } }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "ddd"
  direction: "forward"
  filter: { "b" : { "$gt" : 0 } }
```
### Random reordering with seed 1
`"HJ( ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  HASH_JOIN [ddd.base = base]
  |  |
  |  HASH_JOIN [bbb.b = b]
  |  |  |
  |  |  HASH_JOIN [aaa.base = ccc.base]
  |  |  |  |
  |  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  |  embedAs: "ccc"
  |  |  |  direction: "forward"
  |  |  |  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
  |  |  |
  |  |  HASH_JOIN [a = aaa.a]
  |  |  |  |
  |  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  |  embedAs: "aaa"
  |  |  |  direction: "forward"
  |  |  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "bbb"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "ddd"
  direction: "forward"
  filter: { "b" : { "$gt" : 0 } }
```
### Random reordering with seed 2
`"NLJ( _ = ( NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ), ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ), bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [base = ddd.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "ddd"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : 0 } }
  |
  NESTED_LOOP_JOIN [b = bbb.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "bbb"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |
  HASH_JOIN [a = aaa.a]
  |  |
  |  HASH_JOIN [aaa.base = ccc.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  embedAs: "ccc"
  |  |  direction: "forward"
  |  |  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "aaa"
  |  direction: "forward"
  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
  filter: { "b" : { "$eq" : 3 } }
```
### Random reordering with seed 3
`"HJ( _ = ( NLJ( _ = ( HJ( _ = ( NLJ( ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ), aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  HASH_JOIN [base = ddd.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "ddd"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : 0 } }
  |
  NESTED_LOOP_JOIN [b = bbb.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "bbb"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |
  HASH_JOIN [aaa.a = a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : 3 } }
  |
  NESTED_LOOP_JOIN [ccc.base = aaa.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "aaa"
  |  direction: "forward"
  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  embedAs: "ccc"
  direction: "forward"
  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
```
### Random reordering with seed 4
`"NLJ( _ = ( HJ( ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( HJ( bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ) ) ), ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [base = ddd.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "ddd"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : 0 } }
  |
  HASH_JOIN [ccc.base = aaa.base]
  |  |
  |  HASH_JOIN [aaa.a = a]
  |  |  |
  |  |  HASH_JOIN [bbb.b = b]
  |  |  |  |
  |  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  |  direction: "forward"
  |  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "bbb"
  |  |  direction: "forward"
  |  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "aaa"
  |  direction: "forward"
  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  embedAs: "ccc"
  direction: "forward"
  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
```
### Random reordering with seed 5
`"NLJ( _ = ( HJ( bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( NLJ( _ = ( NLJ( ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ), aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ), ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [base = ddd.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "ddd"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : 0 } }
  |
  HASH_JOIN [bbb.b = b]
  |  |
  |  NESTED_LOOP_JOIN [aaa.a = a]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |
  |  NESTED_LOOP_JOIN [ccc.base = aaa.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "aaa"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "ccc"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "bbb"
  direction: "forward"
  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
```
### Random reordering with seed 6
`"HJ( ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ) ) ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  HASH_JOIN [ddd.base = base]
  |  |
  |  HASH_JOIN [ccc.base = aaa.base]
  |  |  |
  |  |  HASH_JOIN [aaa.a = a]
  |  |  |  |
  |  |  |  HASH_JOIN [b = bbb.b]
  |  |  |  |  |
  |  |  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  |  |  embedAs: "bbb"
  |  |  |  |  direction: "forward"
  |  |  |  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |  |  |  |
  |  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  |  direction: "forward"
  |  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "aaa"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "ccc"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "ddd"
  direction: "forward"
  filter: { "b" : { "$gt" : 0 } }
```
### Random reordering with seed 7
`"NLJ( _ = ( NLJ( _ = ( NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ), bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [b = bbb.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "bbb"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |
  NESTED_LOOP_JOIN [aaa.base = ccc.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "ccc"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
  |
  NESTED_LOOP_JOIN [a = aaa.a]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  embedAs: "aaa"
  |  direction: "forward"
  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |
  HASH_JOIN [base = ddd.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "ddd"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : 0 } }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
  filter: { "b" : { "$eq" : 3 } }
```
### Random reordering with seed 8
`"NLJ( _ = ( NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( NLJ( ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ), aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ) ) ), ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  NESTED_LOOP_JOIN [b = bbb.b]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "bbb"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |
  NESTED_LOOP_JOIN [base = ddd.base]
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "ddd"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : 0 } }
  |
  HASH_JOIN [a = aaa.a]
  |  |
  |  NESTED_LOOP_JOIN [ccc.base = aaa.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "aaa"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  embedAs: "ccc"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  direction: "forward"
  filter: { "b" : { "$eq" : 3 } }
```
### Random reordering with seed 9
`"HJ( ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( _ = ( HJ( bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ), aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  HASH_JOIN [ccc.base = aaa.base]
  |  |
  |  HASH_JOIN [a = aaa.a]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "aaa"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |  |
  |  HASH_JOIN [bbb.b = b]
  |  |  |
  |  |  HASH_JOIN [ddd.base = base]
  |  |  |  |
  |  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  |  direction: "forward"
  |  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "ddd"
  |  |  direction: "forward"
  |  |  filter: { "b" : { "$gt" : 0 } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "bbb"
  |  direction: "forward"
  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  embedAs: "ccc"
  direction: "forward"
  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
```
### Random reordering with seed 10
`"HJ( ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( _ = ( NLJ( _ = ( HJ( _ = ( COLLSCAN [test.base_coll_reorder_md_base] ), bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ), aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ) ) ), ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  HASH_JOIN [ddd.base = base]
  |  |
  |  HASH_JOIN [aaa.base = ccc.base]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  embedAs: "ccc"
  |  |  direction: "forward"
  |  |  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
  |  |
  |  NESTED_LOOP_JOIN [a = aaa.a]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "aaa"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |  |
  |  HASH_JOIN [b = bbb.b]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "bbb"
  |  |  direction: "forward"
  |  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  direction: "forward"
  |  filter: { "b" : { "$eq" : 3 } }
  |
  COLLSCAN [test.base_coll_reorder_md_b]
  embedAs: "ddd"
  direction: "forward"
  filter: { "b" : { "$gt" : 0 } }
```
### Random reordering with seed 11
`"HJ( ccc = ( COLLSCAN [test.base_coll_reorder_md_base] ), _ = ( HJ( _ = ( HJ( ddd = ( COLLSCAN [test.base_coll_reorder_md_b] ), _ = ( HJ( aaa = ( COLLSCAN [test.base_coll_reorder_md_a] ), _ = ( COLLSCAN [test.base_coll_reorder_md_base] ) ) ) ) ), bbb = ( COLLSCAN [test.base_coll_reorder_md_b] ) ) ) )"`
```
PROJECTION_DEFAULT
transformBy: { "_id" : false, "aaa" : { "_id" : false }, "bbb" : { "_id" : false }, "ccc" : { "_id" : false }, "ddd" : { "_id" : false } }
  |
  HASH_JOIN [ccc.base = aaa.base]
  |  |
  |  HASH_JOIN [b = bbb.b]
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  |  embedAs: "bbb"
  |  |  direction: "forward"
  |  |  filter: { "$and" : [ { "b" : { "$eq" : 3 } }, { "base" : { "$gt" : 20 } } ] }
  |  |
  |  HASH_JOIN [ddd.base = base]
  |  |  |
  |  |  HASH_JOIN [aaa.a = a]
  |  |  |  |
  |  |  |  COLLSCAN [test.base_coll_reorder_md_base]
  |  |  |  direction: "forward"
  |  |  |  filter: { "b" : { "$eq" : 3 } }
  |  |  |
  |  |  COLLSCAN [test.base_coll_reorder_md_a]
  |  |  embedAs: "aaa"
  |  |  direction: "forward"
  |  |  filter: { "base" : { "$in" : [ 22, 33 ] } }
  |  |
  |  COLLSCAN [test.base_coll_reorder_md_b]
  |  embedAs: "ddd"
  |  direction: "forward"
  |  filter: { "b" : { "$gt" : 0 } }
  |
  COLLSCAN [test.base_coll_reorder_md_base]
  embedAs: "ccc"
  direction: "forward"
  filter: { "$and" : [ { "b" : { "$lt" : 0 } }, { "base" : { "$in" : [ 22, 33 ] } } ] }
```

