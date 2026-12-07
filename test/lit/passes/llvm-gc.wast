;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --all-features --llvm -S -o - | filecheck %s
;; RUN: wasm-opt %s --all-features --traps-never-happen --llvm -S -o - | filecheck %s --check-prefix=TNH
;; RUN: wasm-opt %s --all-features --fuzz-exec --llvm -o /dev/null

(module
 (type $pair (sub (struct (field $a (mut i32)) (field $b (mut i32)))))
 (type $sub_pair (sub $pair (struct (field $a (mut i32)) (field $b (mut i32)) (field $c i32))))
 (type $imm_pair (struct (field $x i32) (field $y i32)))
 (type $packed (struct (field $b (mut i8)) (field $h i16)))
 (type $arr_i32 (array (mut i32)))
 (type $arr_imm (array (ref $imm_pair)))
 (type $i32_fn (func (param i32) (result i32)))
 (memory $mem 1 10)
 (table $tbl 4 funcref)
 (elem declare func $pure_inc $pure_dec)
 (global $escaped (mut (ref null $pair)) (ref.null none))
 (global $g_imm_pair (ref $imm_pair) (struct.new $imm_pair (i32.const 10) (i32.const 20)))
 (tag $exn (param i32))

 ;; 1. Mutable struct.get CSE across linear memory store AND across struct.set
 ;;    of a different field on the SAME struct!
 ;; CHECK:      (func $gc-struct-cse (
 ;; CHECK:       (struct.get $pair $a
 ;; CHECK:       (i32.store
 ;; CHECK:       (struct.set $pair $b
 ;; CHECK-NOT:   struct.get
 ;; CHECK:       (i32.shl
 (func $gc-struct-cse (export "gc_struct_cse") (param $s (ref $pair)) (param $p i32) (result i32)
  (local $v i32)
  (local.set $v (struct.get $pair $a (local.get $s)))
  (i32.store (local.get $p) (i32.const 42))
  (struct.set $pair $b (local.get $s) (i32.const 99))
  (i32.add (local.get $v) (struct.get $pair $a (local.get $s)))
 )

 ;; 2. Mutable struct.get CSE across LIVE struct.set on an escaping fresh
 ;;    noalias struct.new!
 ;; CHECK:      (func $gc-noalias-alloc (
 ;; CHECK:       (struct.get $pair $a
 ;; CHECK:       (struct.set $pair $a
 ;; CHECK:        (local.tee
 ;; CHECK:         (struct.new $pair
 ;; CHECK:       (global.set $escaped
 ;; CHECK-NOT:   struct.get
 ;; CHECK:       (i32.shl
 (func $gc-noalias-alloc (export "gc_noalias_alloc") (param $s (ref $pair)) (result i32)
  (local $v i32)
  (local $fresh (ref $pair))
  (local.set $v (struct.get $pair $a (local.get $s)))
  (local.set $fresh (struct.new $pair (i32.const 1) (i32.const 2)))
  (struct.set $pair $a (local.get $fresh) (i32.const 77))
  (global.set $escaped (local.get $fresh))
  (i32.add (local.get $v) (struct.get $pair $a (local.get $s)))
 )

 ;; 3. Two struct.new allocations MUST NOT be CSE'd (ref.eq must return 0!).
 ;; CHECK:      (func $gc-alloc-identity (
 ;; CHECK:       (ref.eq
 ;; CHECK:        (struct.new $imm_pair
 ;; CHECK:        (struct.new $imm_pair
 (func $gc-alloc-identity (export "gc_alloc_identity") (result i32)
  (ref.eq
   (struct.new $imm_pair (i32.const 1) (i32.const 2))
   (struct.new $imm_pair (i32.const 1) (i32.const 2))
  )
 )

 ;; 4. Nonnull folding: ref.is_null on non-nullable param folds to 0!
 ;; CHECK:      (func $gc-nonnull-fold (
 ;; CHECK-NEXT:  (i32.const 0)
 (func $gc-nonnull-fold (export "gc_nonnull_fold") (param $s (ref $pair)) (result i32)
  (ref.is_null (local.get $s))
 )

 ;; 5. ref.eq(x, x) folds to 1!
 ;; CHECK:      (func $gc-ref-eq-self (
 ;; CHECK-NEXT:  (i32.const 1)
 (func $gc-ref-eq-self (export "gc_ref_eq_self") (param $x eqref) (result i32)
  (ref.eq (local.get $x) (local.get $x))
 )

 ;; 6. i31.get_u range [0, 2^31): signed < 0 folds to 0!
 ;; CHECK:      (func $gc-i31-range (
 ;; CHECK-NEXT:  (i32.const 0)
 (func $gc-i31-range (export "gc_i31_range") (param $x (ref i31)) (result i32)
  (i32.lt_s (i31.get_u (local.get $x)) (i32.const 0))
 )

 ;; 7. br_on_null + non-nullable local + struct.get.
 ;; CHECK:      (func $gc-br-on-null (
 ;; CHECK:       (ref.is_null
 ;; CHECK:       (struct.get $pair $a
 (func $gc-br-on-null (export "gc_br_on_null") (param $s (ref null $pair)) (result i32)
  (local $nn (ref $pair))
  (block $is_null
   (local.set $nn (br_on_null $is_null (local.get $s)))
   (return (struct.get $pair $a (local.get $nn)))
  )
  (i32.const -1)
 )

 ;; 8. br_on_cast + struct.get on refined ref.
 ;; CHECK:      (func $gc-br-on-cast (
 ;; CHECK:       (ref.test (ref $pair)
 ;; CHECK:       (struct.get $pair $a
 (func $gc-br-on-cast (export "gc_br_on_cast") (param $x anyref) (result i32)
  (block $matched (result (ref $pair))
   (drop (br_on_cast $matched anyref (ref $pair) (local.get $x)))
   (return (i32.const 0))
  )
  (struct.get $pair $a)
 )

 ;; 9. Multivalue tuple arithmetic & return.
 ;; CHECK:      (func $tuple-swap-add (
 ;; CHECK:       (tuple.make 2
 (func $tuple-swap-add (export "tuple_swap_add") (param $x i32) (param $y i32) (result i32 i32)
  (local $t (tuple i32 i32))
  (local.set $t (tuple.make 2 (i32.add (local.get $x) (i32.const 1)) (i32.add (local.get $y) (i32.const 2))))
  (tuple.make 2 (tuple.extract 2 1 (local.get $t)) (tuple.extract 2 0 (local.get $t)))
 )

 ;; 10. table.size CSE across linear memory store.
 ;; CHECK:      (func $table-size-cse (
 ;; CHECK:       (i32.store
 ;; CHECK:       (i32.shl
 ;; CHECK:        (table.size $tbl)
 (func $table-size-cse (export "table_size_cse") (param $p i32) (result i32)
  (local $n i32)
  (local.set $n (table.size $tbl))
  (i32.store (local.get $p) (i32.const 5))
  (i32.add (local.get $n) (table.size $tbl))
 )

 ;; 11. Small try_table function is cleanly preserved (see llvm-try-table.wast
 ;;     for TryTable region optimization tests).
 ;; CHECK:      (func $skip-try-table (
 ;; CHECK:       (try_table
 (func $skip-try-table (export "skip_try_table") (param $x i32) (result i32)
  (block $caught (result i32)
   (try_table (catch $exn $caught)
    (if (local.get $x)
     (then (throw $exn (i32.const 42)))
    )
    (return (i32.add (local.get $x) (i32.const 0)))
   )
  )
 )

 ;; 12. Non-nullable local dominating a loop must NOT retain redundant
 ;; ref.as_non_null wrappers after post-Relooper cleanup.
 ;; CHECK:      (func $gc-nonnull-no-redundant-ref-as (
 ;; CHECK-NOT:   ref.as_non_null
 ;; CHECK:       (loop
 (func $gc-nonnull-no-redundant-ref-as (export "gc_nonnull_no_redundant_ref_as") (param $x anyref) (param $n i32) (result i32)
  (local $p (ref $pair))
  (local $sum i32)
  (local.set $p (ref.cast (ref $pair) (local.get $x)))
  (loop $lp
   (local.set $sum
    (i32.add
     (local.get $sum)
     (if (result i32)
      (ref.test (ref $pair) (local.get $p))
      (then (struct.get $pair $a (local.get $p)))
      (else (struct.get $pair $b (local.get $p)))
     )
    )
   )
   (local.set $n (i32.sub (local.get $n) (i32.const 1)))
   (br_if $lp (local.get $n))
  )
  (local.get $sum)
 )

 ;; 13. Immutable GC global used multiple times is rematerialized directly as
 ;; global.get (no local spill/tee), while dependent struct.get still CSEs.
 ;; CHECK:      (func $gc-imm-global-remat (
 ;; CHECK-NOT:   local.tee
 ;; CHECK-NOT:   local.set
 ;; CHECK:       (i32.shl
 ;; CHECK-NEXT:   (struct.get $imm_pair $x
 ;; CHECK-NEXT:    (global.get $g_imm_pair)
 ;; CHECK:       (array.new_fixed $arr_imm 3
 ;; CHECK-NEXT:   (global.get $g_imm_pair)
 ;; CHECK-NEXT:   (struct.new $imm_pair
 ;; CHECK:        (global.get $g_imm_pair)
 (func $gc-imm-global-remat (export "gc_imm_global_remat") (param $p i32) (result (ref $arr_imm))
  (i32.store (local.get $p)
   (i32.add
    (struct.get $imm_pair $x (global.get $g_imm_pair))
    (struct.get $imm_pair $x (global.get $g_imm_pair))
   )
  )
  (array.new_fixed $arr_imm 3
   (global.get $g_imm_pair)
   (struct.new $imm_pair (i32.const 1) (i32.const 2))
   (global.get $g_imm_pair)
  )
 )

 ;; 14. Under --traps-never-happen, a dereferenced nullable ref marks the arg
 ;; `nonnull noundef`, folding a dominated ref.is_null check away.
 ;; TNH:      (func $gc-tnh-nonnull-prop (
 ;; TNH-NOT:   ref.is_null
 ;; TNH:       (struct.get $pair $a
 (func $gc-tnh-nonnull-prop (export "gc_tnh_nonnull_prop") (param $s (ref null $pair)) (result i32)
  (local $v i32)
  (local.set $v (struct.get $pair $a (local.get $s)))
  (if (result i32) (ref.is_null (local.get $s))
   (then (i32.const 999))
   (else (local.get $v))
  )
 )

 ;; 15. Under --traps-never-happen, a guarded dereference MUST NOT be hoisted
 ;; above its condition or eliminate a post-merge ref.is_null check.
 ;; TNH:      (func $gc-tnh-no-speculate-guard (
 ;; TNH:       (if
 ;; TNH:        (local.get $1)
 ;; TNH:        (then
 ;; TNH:         (struct.get $pair $a
 ;; TNH:       (ref.is_null
 (func $gc-tnh-no-speculate-guard (export "gc_tnh_no_speculate_guard") (param $s (ref null $pair)) (param $cond i32) (result i32)
  (local $v i32)
  (if (local.get $cond)
   (then (local.set $v (struct.get $pair $a (local.get $s))))
  )
  (if (result i32) (ref.is_null (local.get $s))
   (then (i32.const 999))
   (else (local.get $v))
  )
 )

 ;; 16. Statically non-nullable immutable struct.get is speculatable (even
 ;; without --traps-never-happen), letting LICM hoist it out of a conditional
 ;; inside a loop and collapse the loop entirely.
 ;; CHECK:      (func $gc-speculate-imm-struct-get (
 ;; CHECK-NOT:   (loop
 ;; CHECK:       (i32.mul
 ;; CHECK:       (struct.get $imm_pair $x
 (func $gc-speculate-imm-struct-get (export "gc_speculate_imm_struct_get") (param $s (ref $imm_pair)) (param $n i32) (param $c i32) (result i32)
  (local $i i32)
  (local $sum i32)
  (loop $lp
   (if (local.get $c)
    (then (local.set $sum (i32.add (local.get $sum) (struct.get $imm_pair $x (local.get $s)))))
   )
   (local.set $i (i32.add (local.get $i) (i32.const 1)))
   (br_if $lp (i32.lt_s (local.get $i) (local.get $n)))
  )
  (local.get $sum)
 )

 ;; 17. Statically non-nullable array.len is speculatable and hoists out of a
 ;; conditional inside a loop.
 ;; CHECK:      (func $gc-speculate-array-len (
 ;; CHECK-NOT:   (loop
 ;; CHECK:       (i32.mul
 ;; CHECK:       (array.len
 (func $gc-speculate-array-len (export "gc_speculate_array_len") (param $a (ref $arr_i32)) (param $n i32) (param $c i32) (result i32)
  (local $i i32)
  (local $sum i32)
  (loop $lp
   (if (local.get $c)
    (then (local.set $sum (i32.add (local.get $sum) (array.len (local.get $a)))))
   )
   (local.set $i (i32.add (local.get $i) (i32.const 1)))
   (br_if $lp (i32.lt_s (local.get $i) (local.get $n)))
  )
  (local.get $sum)
 )

 ;; 18. Nullable immutable struct.get must NOT be marked speculatable (even
 ;; under --traps-never-happen), so it stays guarded inside the loop.
 ;; CHECK:      (func $gc-no-speculate-nullable-imm (
 ;; CHECK:       (loop
 ;; CHECK:        (struct.get $imm_pair $x
 ;; TNH:        (func $gc-no-speculate-nullable-imm (
 ;; TNH:         (loop
 ;; TNH:          (struct.get $imm_pair $x
 (func $gc-no-speculate-nullable-imm (export "gc_no_speculate_nullable_imm") (param $s (ref null $imm_pair)) (param $n i32) (param $c i32) (result i32)
  (local $i i32)
  (local $sum i32)
  (loop $lp
   (if (local.get $c)
    (then (local.set $sum (i32.add (local.get $sum) (struct.get $imm_pair $x (local.get $s)))))
   )
   (local.set $i (i32.add (local.get $i) (i32.const 1)))
   (br_if $lp (i32.lt_s (local.get $i) (local.get $n)))
  )
  (local.get $sum)
 )

 ;; 19. WasmGCOptPass: struct.new -> struct.get forwarding (both mutable and
 ;; immutable fields) + dead struct.new elimination!
 ;; CHECK:      (func $gc-opt-struct-new-fwd (
 ;; CHECK-NOT:   struct.new
 ;; CHECK-NOT:   struct.get
 ;; CHECK:       (i32.or
 ;; CHECK-NEXT:   (i32.shl
 (func $gc-opt-struct-new-fwd (export "gc_opt_struct_new_fwd") (param $x i32) (result i32)
  (local $s (ref $sub_pair))
  (local.set $s (struct.new $sub_pair (local.get $x) (i32.const 7) (i32.add (local.get $x) (i32.const 1))))
  (i32.add
   (struct.get $sub_pair $a (local.get $s))
   (struct.get $sub_pair $c (local.get $s))
  )
 )

 ;; 20. WasmGCOptPass: struct.new_default -> struct.get folds to 0 and drops
 ;; the dead allocation.
 ;; CHECK:      (func $gc-opt-struct-new-default (
 ;; CHECK-NOT:   struct.new
 ;; CHECK-NOT:   struct.get
 ;; CHECK:       (i32.const 0)
 (func $gc-opt-struct-new-default (export "gc_opt_struct_new_default") (result i32)
  (local $s (ref $pair))
  (local.set $s (struct.new_default $pair))
  (i32.add
   (struct.get $pair $a (local.get $s))
   (struct.get $pair $b (local.get $s))
  )
 )

 ;; 21. WasmGCOptPass: packed i8/i16 struct.new -> struct.get_s / struct.get_u
 ;; preserves sign- and zero-extension semantics.
 ;; CHECK:      (func $gc-opt-packed-fwd (
 ;; CHECK-NOT:   struct.new
 ;; CHECK-NOT:   struct.get
 ;; CHECK:       (i32.const 65534)
 (func $gc-opt-packed-fwd (export "gc_opt_packed_fwd") (result i32)
  (local $s (ref $packed))
  (local.set $s (struct.new $packed (i32.const 255) (i32.const -1)))
  ;; struct.get_s i8(255) = -1, struct.get_u i16(-1) = 65535 -> sum = 65534
  (i32.add
   (struct.get_s $packed $b (local.get $s))
   (struct.get_u $packed $h (local.get $s))
  )
 )

 ;; 22. WasmGCOptPass: struct.set -> dominated struct.get forwarding (even
 ;; across a struct.set on a different field and after struct.new).
 ;; CHECK:      (func $gc-opt-struct-set-fwd (
 ;; CHECK-NOT:   struct.get
 ;; CHECK:       (struct.set $pair $a
 ;; CHECK:       (struct.set $pair $b
 ;; CHECK:       (i32.add
 (func $gc-opt-struct-set-fwd (export "gc_opt_struct_set_fwd") (param $s (ref $pair)) (param $v i32) (result i32)
  (struct.set $pair $a (local.get $s) (local.get $v))
  (struct.set $pair $b (local.get $s) (i32.const 5))
  (i32.add (struct.get $pair $a (local.get $s)) (struct.get $pair $b (local.get $s)))
 )

 ;; 23. WasmGCOptPass negative test: mutable struct.new before a loop mutated on
 ;; the backedge MUST NOT fold to the initial value.
 ;; CHECK:      (func $gc-opt-no-fwd-loop-clobber (
 ;; CHECK:       (loop
 ;; CHECK:        (struct.get $pair $a
 ;; CHECK:        (struct.set $pair $a
 (func $gc-opt-no-fwd-loop-clobber (export "gc_opt_no_fwd_loop_clobber") (param $n i32) (result i32)
  (local $s (ref $pair))
  (local $sum i32)
  (local $i i32)
  (local.set $s (struct.new $pair (i32.const 1) (i32.const 0)))
  (loop $lp
   (local.set $sum (i32.add (local.get $sum) (struct.get $pair $a (local.get $s))))
   (struct.set $pair $a (local.get $s) (i32.add (local.get $i) (i32.const 10)))
   (local.set $i (i32.add (local.get $i) (i32.const 1)))
   (br_if $lp (i32.lt_s (local.get $i) (local.get $n)))
  )
  (local.get $sum)
 )

 ;; 24. WasmGCOptPass: immutable field of escaping struct.new STILL forwards
 ;; across an unknown mutating call, while mutable field does NOT.
 (func $mutate_pair (param $p (ref $pair))
  (struct.set $pair $a (local.get $p) (i32.const 42))
 )
 ;; CHECK:      (func $gc-opt-imm-across-call (
 ;; CHECK:       (call $mutate_pair
 ;; CHECK:       (struct.get $sub_pair $a
 ;; CHECK-NOT:   (struct.get $sub_pair $c
 (func $gc-opt-imm-across-call (export "gc_opt_imm_across_call") (param $x i32) (result i32)
  (local $s (ref $sub_pair))
  (local.set $s (struct.new $sub_pair (i32.const 1) (i32.const 2) (local.get $x)))
  (call $mutate_pair (local.get $s))
  (i32.add
   (struct.get $sub_pair $a (local.get $s))
   (struct.get $sub_pair $c (local.get $s))
  )
 )

 ;; 25. WasmGCOptPass: array.len on array.new / array.new_fixed folds to length
 ;; and removes dead allocations.
 ;; CHECK:      (func $gc-opt-array-len (
 ;; CHECK-NOT:   array.new
 ;; CHECK-NOT:   array.len
 ;; CHECK:       (i32.add
 ;; CHECK:        (i32.const 3)
 (func $gc-opt-array-len (export "gc_opt_array_len") (param $n i32) (result i32)
  (i32.add
   (array.len (array.new $arr_i32 (i32.const 9) (local.get $n)))
   (array.len (array.new_fixed $arr_i32 3 (i32.const 1) (i32.const 2) (i32.const 3)))
  )
 )

 ;; 26. WasmGCOptPass: exact ref.test and ref.cast on struct.new and ref.null.
 ;; CHECK:      (func $gc-opt-exact-test-cast (
 ;; CHECK-NOT:   ref.test
 ;; CHECK-NOT:   ref.cast
 ;; CHECK-NOT:   struct.new
 ;; CHECK:       (i32.const 102)
 (func $gc-opt-exact-test-cast (export "gc_opt_exact_test_cast") (result i32)
  (local $a anyref)
  (local.set $a (struct.new $sub_pair (i32.const 100) (i32.const 0) (i32.const 0)))
  (i32.add
   (i32.add
    (ref.test (ref $pair) (local.get $a))
    (ref.test (ref $imm_pair) (local.get $a))
   )
   (i32.add
    (ref.test (ref null $pair) (ref.null none))
    (struct.get $pair $a (ref.cast (ref $pair) (local.get $a)))
   )
  )
 )

 ;; 27. ref.test is NOT marked Speculatable, so SimplifyCFG must not hoist it
 ;; unconditionally out of a short-circuit null guard (`if (is_null) 0 else
 ;; ref.test`).
 ;; CHECK:      (func $gc-no-speculate-ref-test (
 ;; CHECK:       (if
 ;; CHECK-NEXT:   (ref.is_null
 ;; CHECK:       (ref.test (ref $pair)
 (func $gc-no-speculate-ref-test (export "gc_no_speculate_ref_test") (param $x anyref) (result i32)
  (if (result i32)
   (if (result i32) (ref.is_null (local.get $x))
    (then (i32.const 0))
    (else (ref.test (ref $pair) (local.get $x)))
   )
   (then (struct.get $pair $a (ref.cast (ref $pair) (local.get $x))))
   (else (i32.const -1))
  )
 )

 ;; 28. Even without Speculatable, ref.test still has NoUnwind + WillReturn +
 ;; MemoryEffects::none(), so duplicate ref.test CSEs and unused ref.test DCEs.
 ;; CHECK:      (func $gc-ref-test-cse-dce (
 ;; CHECK:       (ref.test (ref $pair)
 ;; CHECK-NOT:   ref.test
 (func $gc-ref-test-cse-dce (export "gc_ref_test_cse_dce") (param $x anyref) (result i32)
  (drop (ref.test (ref $imm_pair) (local.get $x)))
  (i32.add
   (ref.test (ref $pair) (local.get $x))
   (ref.test (ref $pair) (local.get $x))
  )
 )

 ;; 29. A callee that allocates a fresh GC object without writing global state
 ;; must NOT be treated as memory(none) / CSE'd: two calls must produce distinct
 ;; objects with independent mutable state (and ref.eq == 0).
 (func $alloc_pair (param $x i32) (result (ref $pair))
  (struct.new $pair (local.get $x) (i32.const 0))
 )
 ;; CHECK:      (func $gc-no-cse-alloc-call (
 ;; CHECK:       (call $alloc_pair
 ;; CHECK:       (call $alloc_pair
 (func $gc-no-cse-alloc-call (export "gc_no_cse_alloc_call") (param $x i32) (result i32)
  (local $p1 (ref $pair))
  (local $p2 (ref $pair))
  (local.set $p1 (call $alloc_pair (local.get $x)))
  (local.set $p2 (call $alloc_pair (local.get $x)))
  (struct.set $pair $a (local.get $p1) (i32.const 10))
  (struct.set $pair $a (local.get $p2) (i32.const 20))
  (i32.add
   (i32.add
    (struct.get $pair $a (local.get $p1))
    (struct.get $pair $a (local.get $p2))
   )
   (ref.eq (local.get $p1) (local.get $p2))
  )
 )

 ;; 30. A loop-invariant call to a GC allocator must NOT be hoisted out of a
 ;; loop by LICM (each iteration must get a distinct object).
 ;; CHECK:      (func $gc-no-licm-alloc-call (
 ;; CHECK:       (loop
 ;; CHECK:        (call $alloc_pair
 (func $gc-no-licm-alloc-call (export "gc_no_licm_alloc_call") (param $n i32) (result i32)
  (local $i i32)
  (local $prev (ref null $pair))
  (local $cur (ref $pair))
  (local $same i32)
  (loop $lp
   (if (i32.lt_s (local.get $i) (local.get $n))
    (then
     (local.set $cur (call $alloc_pair (i32.const 1)))
     (local.set $same (i32.add (local.get $same) (ref.eq (local.get $prev) (local.get $cur))))
     (local.set $prev (local.get $cur))
     (local.set $i (i32.add (local.get $i) (i32.const 1)))
     (br $lp)
    )
   )
  )
  (local.get $same)
 )

 ;; 31. call_indirect reads the table, so two call_indirects separated by
 ;; table.set must NOT be CSE'd even when all target functions are pure.
 (func $pure_inc (type $i32_fn) (param $x i32) (result i32)
  (i32.add (local.get $x) (i32.const 1))
 )
 (func $pure_dec (type $i32_fn) (param $x i32) (result i32)
  (i32.sub (local.get $x) (i32.const 1))
 )
 ;; CHECK:      (func $gc-call-indirect-no-cse-across-table-set (
 ;; CHECK:       (call_indirect $tbl (type $i32_fn)
 ;; CHECK:       (table.set $tbl
 ;; CHECK:       (call_indirect $tbl (type $i32_fn)
 (func $gc-call-indirect-no-cse-across-table-set (export "gc_call_indirect_no_cse_across_table_set") (param $x i32) (result i32)
  (local $a i32)
  (local $b i32)
  (table.set $tbl (i32.const 0) (ref.func $pure_inc))
  (local.set $a (call_indirect $tbl (type $i32_fn) (local.get $x) (i32.const 0)))
  (table.set $tbl (i32.const 0) (ref.func $pure_dec))
  (local.set $b (call_indirect $tbl (type $i32_fn) (local.get $x) (i32.const 0)))
  (i32.add (local.get $a) (local.get $b))
 )

 ;; 32. A transitive wrapper around an allocator must ALSO not be CSE'd.
 (func $alloc_pair_wrapper (param $x i32) (result (ref $pair))
  (call $alloc_pair (local.get $x))
 )
 ;; CHECK:      (func $gc-no-cse-transitive-alloc-call (
 ;; CHECK:       (call $alloc_pair_wrapper
 ;; CHECK:       (call $alloc_pair_wrapper
 (func $gc-no-cse-transitive-alloc-call (export "gc_no_cse_transitive_alloc_call") (param $x i32) (result i32)
  (local $p1 (ref $pair))
  (local $p2 (ref $pair))
  (local.set $p1 (call $alloc_pair_wrapper (local.get $x)))
  (local.set $p2 (call $alloc_pair_wrapper (local.get $x)))
  (struct.set $pair $a (local.get $p1) (i32.const 10))
  (struct.set $pair $a (local.get $p2) (i32.const 20))
  (i32.add
   (i32.add
    (struct.get $pair $a (local.get $p1))
    (struct.get $pair $a (local.get $p2))
   )
   (ref.eq (local.get $p1) (local.get $p2))
  )
 )

 ;; 33. A pure non-allocating callee returning a reference (like an immutable
 ;; interface vtable lookup) keeps memory(none) and CAN be hoisted by LICM
 ;; under --traps-never-happen.
 (func $lookup_imm_pair (param $a (ref $arr_imm)) (param $idx i32) (result (ref $imm_pair))
  (array.get $arr_imm (local.get $a) (local.get $idx))
 )
 ;; TNH-LABEL: (func $gc-licm-pure-ref-getter-call (
 ;; TNH:        (call $lookup_imm_pair
 ;; TNH:        (loop
 ;; TNH-NOT:     call $lookup_imm_pair
 ;; TNH:         (i32.const 0)
 (func $gc-licm-pure-ref-getter-call (export "gc_licm_pure_ref_getter_call") (param $a (ref $arr_imm)) (param $n i32) (result i32)
  (local $i i32)
  (local $sum i32)
  (if (i32.gt_s (local.get $n) (i32.const 0))
   (then
    (loop $lp
     (local.set $sum
      (i32.xor
       (i32.rotl (local.get $sum) (i32.const 3))
       (i32.add
        (local.get $i)
        (struct.get $imm_pair $x (call $lookup_imm_pair (local.get $a) (i32.const 0)))
       )
      )
     )
     (local.set $i (i32.add (local.get $i) (i32.const 1)))
     (br_if $lp (i32.lt_s (local.get $i) (local.get $n)))
    )
   )
  )
  (local.get $sum)
 )

 ;; 34. Early in-place IV update keeps `i + 1` at the top of a loop BEFORE a
 ;; trapping array.get (preventing SimplifyLocals from sinking the step past
 ;; array.get to the bottom of the loop).
 ;; CHECK:      (func $gc-early-iv-above-array-get (
 ;; CHECK:       (loop
 ;; CHECK-NEXT:   (local.set
 ;; CHECK-NEXT:    (i32.add
 ;; CHECK-NEXT:     (local.tee
 ;; CHECK:        (array.get $arr_i32
 (func $gc-early-iv-above-array-get (export "gc_early_iv_above_array_get") (param $a (ref $arr_i32)) (param $n i32) (result i32)
  (local $i i32)
  (local $old i32)
  (local $sum i32)
  (if (i32.gt_s (local.get $n) (i32.const 0))
   (then
    (loop $lp
     (local.set $i (i32.add (local.tee $old (local.get $i)) (i32.const 1)))
     (local.set $sum
      (i32.add (local.get $sum) (array.get $arr_i32 (local.get $a) (local.get $old)))
     )
     (br_if $lp (i32.ne (local.get $old) (local.get $n)))
    )
   )
  )
  (local.get $sum)
 )
)
