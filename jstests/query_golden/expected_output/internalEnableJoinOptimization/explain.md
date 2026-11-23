## 1. Test getting rejected plan out of explain
### Cheapest plan (no ALL plans enum)
usedJoinOptimization: true

### Winning plan
```
NESTED_LOOP_JOIN [a2.a = a3.a,a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a1.a = a2.a,a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  direction: "forward"
```
### Rejected plans (total: 1)
```
HASH_JOIN [a2.a = a3.a,a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a1.a = a2.a,a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  direction: "forward"
```

### ALL plans, subset level 0 only
usedJoinOptimization: true

### Rejected plans (total: 1)
```
HASH_JOIN [a2.a = a3.a,a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a1.a = a2.a,a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  direction: "forward"
```

### ALL plans, subset level 1 only 
usedJoinOptimization: true

### Rejected plans (total: 1)
```
HASH_JOIN [a2.a = a3.a,a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a1.a = a2.a,a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  direction: "forward"
```

### ALL plans, subset level 2 only 
usedJoinOptimization: true

### Rejected plans (total: 1)
```
HASH_JOIN [a2.a = a3.a,a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a1.a = a2.a,a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  direction: "forward"
```

### ALL plans, subset level 3 only 
usedJoinOptimization: true

### Rejected plans (total: 23)
Too many plans, printing only top 3 by cost.
```
NESTED_LOOP_JOIN [a1.a = a2.a,a3.a = a2.a,a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  direction: "forward"
```
```
NESTED_LOOP_JOIN [a = a1.a,a2.a = a1.a,a3.a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a2.a = a3.a,a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  direction: "forward"
```
```
NESTED_LOOP_JOIN [a1.a = a,a2.a = a,a3.a = a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a2.a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a1.a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  embedAs: "a1"
  direction: "forward"
```

### ALL plans, all levels
usedJoinOptimization: true

### Rejected plans (total: 431)
Too many plans, printing only top 3 by cost.
```
NESTED_LOOP_JOIN [a2.a = a3.a,a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a1.a = a2.a,a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a1.a = a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  embedAs: "a1"
  direction: "forward"
```
```
NESTED_LOOP_JOIN [a2.a = a3.a,a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a1.a,a2.a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a2.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a2"
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  direction: "forward"
```
```
NESTED_LOOP_JOIN [a2.a = a3.a,a = a3.a,a1.a = a3.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a3"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a = a1.a,a2.a = a1.a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  embedAs: "a1"
  |  direction: "forward"
  |
  NESTED_LOOP_JOIN [a2.a = a]
  |  |
  |  COLLSCAN [test.explain_md]
  |  direction: "forward"
  |
  COLLSCAN [test.explain_md]
  embedAs: "a2"
  direction: "forward"
```

