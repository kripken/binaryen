;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --all-features --llvm --pass-arg=llvm-always-lift@1 -S -o - | filecheck %s
;; RUN: wasm-opt %s --all-features --traps-never-happen --llvm --pass-arg=llvm-always-lift@1 -S -o - | filecheck %s --check-prefix=TNH
;; RUN: wasm-opt %s --all-features --closed-world --llvm --pass-arg=llvm-always-lift@1 -S -o - | filecheck %s --check-prefix=CW
;; RUN: wasm-opt %s --all-features --fuzz-exec --llvm --pass-arg=llvm-always-lift@1 -o /dev/null

(module
 (type $box (struct (field (mut i32))))
 (type $bytes (array (mut i8)))
 (type $sbytes (shared (array (mut i8))))
 (type $s_i64 (shared (struct (field (mut i64)))))
 (type $s_eq (shared (struct (field (mut (ref null (shared eq)))))))
 (type $i32_fn (func (result i32)))
 (memory $mem 1 2)
 (memory $smem 1 2 shared)
 (memory $a:b 1 1)
 (memory $c 1 1)
 (memory $a 1 1)
 (memory $b:c 1 1)
 (data $dseg "abcd")
 (table $tbl 2 funcref)
 (elem (i32.const 0) $ret-1 $ret-2)
 (global $g (mut i32) (i32.const 0))
 (tag $exn (param i32))

 ;; 1. FP16 loads and stores (bytes == 2, type == f32) must NOT be miscompiled
 ;; into 4-byte f32.load / f32.store.
 ;; CHECK:      (func $fp16-load-store
 ;; CHECK:       (f32.store_f16
 ;; CHECK:       (f32.load_f16
 ;; TNH:        (func $fp16-load-store
 ;; TNH:         (f32.store_f16
 ;; TNH:         (f32.load_f16
 ;; CW:         (func $fp16-load-store
 ;; CW:          (f32.store_f16
 ;; CW:          (f32.load_f16
 (func $fp16-load-store (export "fp16_load_store") (param $p i32) (param $v f32) (result f32)
  (f32.store_f16 $mem (local.get $p) (local.get $v))
  (f32.load_f16 $mem (local.get $p))
 )

 ;; 2. Under --traps-never-happen, a guarded trapping trunc must NOT be
 ;; speculated as a trapping trunc into a select (must become trunc_sat or stay
 ;; guarded).
 ;; CHECK:      (func $guarded-trunc-no-speculate-trap
 ;; CHECK:       (if (result i32)
 ;; CHECK:        (i32.trunc_f32_s
 ;; TNH:        (func $guarded-trunc-no-speculate-trap
 ;; TNH-NOT:     i32.trunc_f32_s
 ;; TNH:         (i32.trunc_sat_f32_s
 (func $guarded-trunc-no-speculate-trap (export "guarded_trunc_no_speculate_trap") (param $c i32) (param $x f32) (result i32)
  (if (result i32) (local.get $c)
   (then (i32.trunc_f32_s (local.get $x)))
   (else (i32.const 0))
  )
 )

 ;; 3. Pure return_call must NOT allow DSE to delete prior stores to globals,
 ;; memory, or passed GC objects.
 (func $pure-id-box (param $b (ref $box)) (result (ref $box))
  (local.get $b)
 )
 (func $pure-zero (result i32)
  (i32.const 0)
 )
 ;; CHECK:      (func $return-call-preserves-gc-store
 ;; CHECK:       (struct.set $box 0
 ;; CHECK:       (return_call $pure-id-box
 (func $return-call-preserves-gc-store (result (ref $box))
  (local $b (ref $box))
  (local.set $b (struct.new $box (i32.const 1)))
  (struct.set $box 0 (local.get $b) (i32.const 42))
  (return_call $pure-id-box (local.get $b))
 )
 (func $test-return-call-gc (export "test_return_call_gc") (result i32)
  (struct.get $box 0 (call $return-call-preserves-gc-store))
 )
 ;; CHECK:      (func $return-call-preserves-global-store
 ;; CHECK:       (global.set $g
 ;; CHECK:        (i32.const 42)
 ;; CHECK:       (return_call $pure-zero
 (func $return-call-preserves-global-store (export "return_call_preserves_global_store") (param $c i32) (result i32)
  (global.set $g (i32.const 42))
  (if (local.get $c)
   (then
    (return_call $pure-zero)
   )
  )
  (global.set $g (i32.const 99))
  (i32.const 1)
 )
 (func $get-g (export "get_g") (result i32)
  (global.get $g)
 )

 ;; 4. call_indirect reads mutable table state: neither a direct call_indirect
 ;; function nor a wrapper calling it may be marked @binaryen.idempotent, and
 ;; calls across table.set must NOT be CSE'd under --closed-world.
 (func $ret-1 (type $i32_fn) (result i32)
  (i32.const 1)
 )
 ;; CW:         (func $ret-2
 (func $ret-2 (type $i32_fn) (result i32)
  (i32.const 2)
 )
 ;; CW-NOT:     @binaryen.idempotent
 ;; CW:         (func $indirect-caller
 (func $indirect-caller (result i32)
  (call_indirect $tbl (type $i32_fn) (i32.const 0))
 )
 ;; CW-NOT:     @binaryen.idempotent
 ;; CW:         (func $indirect-wrapper
 (func $indirect-wrapper (result i32)
  (call $indirect-caller)
 )
 ;; CW:         (func $call-indirect-across-table-set
 ;; CW:          (call $indirect-wrapper)
 ;; CW:          (table.set $tbl
 ;; CW:          (call $indirect-wrapper)
 (func $call-indirect-across-table-set (export "call_indirect_across_table_set") (result i32)
  (local $a i32)
  (local.set $a (call $indirect-wrapper))
  (table.set $tbl (i32.const 0) (ref.func $ret-2))
  (i32.add (local.get $a) (call $indirect-wrapper))
 )

 ;; 5. array.new_data/array.new_elem read passive segments and observe
 ;; data.drop/elem.drop: helpers reading passive segments must NOT be marked
 ;; @binaryen.idempotent and calls across data.drop must NOT be CSE'd.
 ;; CHECK:      (func $call-indirect-across-table-set
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $read-passive-data
 ;; TNH:        (func $call-indirect-across-table-set
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $read-passive-data
 (func $read-passive-data (param $len i32) (result i32)
  (array.get_u $bytes
   (array.new_data $bytes $dseg (i32.const 0) (local.get $len))
   (i32.const 0)
  )
 )
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $read-passive-data-wrapper
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $read-passive-data-wrapper
 (func $read-passive-data-wrapper (param $len i32) (result i32)
  (call $read-passive-data (local.get $len))
 )
 ;; CHECK:      (func $passive-data-across-drop
 ;; CHECK:       (call $read-passive-data-wrapper
 ;; CHECK:       (data.drop $dseg)
 ;; CHECK:       (call $read-passive-data-wrapper
 ;; TNH:        (func $passive-data-across-drop
 ;; TNH:         (call $read-passive-data-wrapper
 ;; TNH:         (call $read-passive-data-wrapper
 (func $passive-data-across-drop (export "passive_data_across_drop") (param $len i32) (result i32)
  (local $a i32)
  (local.set $a (call $read-passive-data-wrapper (local.get $len)))
  (data.drop $dseg)
  (i32.add (local.get $a) (call $read-passive-data-wrapper (local.get $len)))
 )

 ;; 6. Shared memory.size has SeqCst synchronization semantics: it must NOT be
 ;; marked @binaryen.removable.if.unused and must NOT be hoisted out of loops.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $shared-mem-size
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH:        (func $shared-mem-size
 (func $shared-mem-size (export "shared_mem_size") (result i32)
  (memory.size $smem)
 )
 ;; CHECK:      (func $shared-mem-size-spin
 ;; CHECK:       (loop $
 ;; CHECK:        (memory.size $smem)
 (func $shared-mem-size-spin (param $target i32)
  (loop $lp
   (br_if $lp (i32.lt_u (memory.size $smem) (local.get $target)))
  )
 )

 ;; 7. Callees throwing via legacy `try ... delegate` populate delegateTargets
 ;; rather than throws_: callers must NOT delete calls to them or mark them
 ;; @binaryen.idempotent / @binaryen.removable.if.unused.
 (func $throw-via-delegate (param $c i32) (result i32)
  (try
   (do
    (if (local.get $c)
     (then (throw $exn (i32.const 1)))
    )
   )
   (delegate 0)
  )
  (i32.const 7)
 )
 ;; CHECK:      (func $throw-via-delegate
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $call-throw-via-delegate
 ;; CHECK:       (call $throw-via-delegate
 ;; TNH:        (func $throw-via-delegate
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $call-throw-via-delegate
 ;; TNH:         (call $throw-via-delegate
 (func $call-throw-via-delegate (export "call_throw_via_delegate") (param $c i32)
  (drop (call $throw-via-delegate (local.get $c)))
 )

 ;; 8. Infinite tail-call recursion can diverge without trapping even under
 ;; --traps-never-happen: calls to tail-recursive callees must NOT be deleted
 ;; or marked @binaryen.removable.if.unused / @binaryen.idempotent.
 (func $tail-spin
  (return_call $tail-spin)
 )
 ;; CHECK:      (func $tail-spin
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $call-tail-spin
 ;; CHECK:       (call $tail-spin)
 ;; TNH:        (func $tail-spin
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $call-tail-spin
 ;; TNH:         (call $tail-spin)
 (func $call-tail-spin (result i32)
  (call $tail-spin)
  (i32.const 1)
 )

 ;; 9. sanitizeOuterLabels must NOT rename outer $block$0 to $__orig_block$0
 ;; when an inner block is already named $__orig_block$0 (which would capture
 ;; (br $block$0 42) and return 99 instead of 42!).
 ;; CHECK:      (func $sanitize-outer-label-no-capture
 ;; CHECK:       (i32.const 42)
 (func $sanitize-outer-label-no-capture (export "sanitize_outer_label_no_capture") (param $x i32) (result i32)
  (block $block$0 (result i32)
   (drop
    (block $__orig_block$0 (result i32)
     (try_table (catch $exn $__orig_block$0)
      (if (i32.ge_s (i32.add (local.get $x) (i32.mul (local.get $x) (i32.const 3))) (i32.const -1000000))
       (then
        (br $block$0 (i32.const 42))
       )
      )
     )
     (i32.const 0)
    )
   )
   (i32.const 99)
  )
 )

 ;; 10. Outer labels named $switch$... / $__llvm_desc_... inside a TryTable
 ;; function must be sanitized so Relooper switch blocks never collide with
 ;; outer labels.
 ;; CHECK:      (func $switch-label-no-collide
 (func $switch-label-no-collide (export "switch_label_no_collide") (param $x i32) (result i32)
  (local $r i32)
  (block $switch$1$default (result i32)
   (block $switch$1$leave
    (block $catch (result i32)
     (try_table (catch $exn $catch)
      (block $d
       (block $c3
        (block $c2
         (block $c1
          (block $c0
           (br_table $c0 $c1 $c2 $c3 $d (local.get $x))
          )
          (local.set $r (i32.const 10))
          (br $d)
         )
         (local.set $r (i32.const 20))
         (br $d)
        )
        (local.set $r (i32.const 30))
        (br $d)
       )
       (local.set $r (i32.const 40))
       (br $switch$1$default (i32.add (local.get $r) (i32.const 7)))
      )
      (br $switch$1$leave)
     )
     (unreachable)
    )
    (return)
   )
   (local.get $r)
  )
 )

 ;; 11. Blocking waits (memory.atomic.wait / struct.wait) may block forever
 ;; without trapping: under --traps-never-happen they must NOT be marked
 ;; WillReturn and deleted before unreachable.
 ;; CHECK:      (func $atomic-wait-before-unreachable
 ;; CHECK:       (memory.atomic.wait32 $smem
 ;; TNH:        (func $atomic-wait-before-unreachable
 ;; TNH:         (memory.atomic.wait32 $smem
 (func $atomic-wait-before-unreachable (param $p i32)
  (drop (memory.atomic.wait32 $smem (local.get $p) (i32.const 0) (i64.const -1)))
  (unreachable)
 )

 ;; 12a. struct.wait supports i64 and (ref null (shared eq)) expected fields,
 ;; not just i32.
 ;; CHECK:      (func $struct-wait-i64
 ;; CHECK:       (struct.wait $s_i64 0
 (func $struct-wait-i64 (param $s (ref $s_i64)) (param $wq (ref (shared waitqueue))) (param $exp i64) (result i32)
  (struct.wait $s_i64 0 (local.get $s) (local.get $wq) (local.get $exp) (i64.const 0))
 )
 ;; CHECK:      (func $struct-wait-ref
 ;; CHECK:       (struct.wait $s_eq 0
 (func $struct-wait-ref (param $s (ref $s_eq)) (param $wq (ref (shared waitqueue))) (param $exp (ref null (shared eq))) (result i32)
  (struct.wait $s_eq 0 (local.get $s) (local.get $wq) (local.get $exp) (i64.const 0))
 )

 ;; 12b. String operations on (shared extern) must use addrspace(22) instead of
 ;; hardcoding unshared addrspace(12) and crashing LLVM CreateCall.
 ;; Also (19): string.eq on (ref null (shared extern)) traps on non-string
 ;; externrefs, so it must NOT be marked @binaryen.removable.if.unused.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $string-ops-shared-extern
 ;; CHECK-DAG:   (string.test
 ;; CHECK-DAG:   (string.eq
 (func $string-ops-shared-extern (param $a (ref null (shared extern))) (param $b (ref null (shared extern))) (result i32)
  (i32.add
   (string.test (local.get $a))
   (string.eq (local.get $a) (local.get $b))
  )
 )

 ;; 19. Guarded string.measure_wtf16 on non-null (ref extern) can still trap on
 ;; non-string host objects: it must NOT be speculated out of an `if` or marked
 ;; @binaryen.removable.if.unused.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $string-measure-guarded-extern
 ;; CHECK:       (if (result i32)
 ;; CHECK:        (string.measure_wtf16
 (func $string-measure-guarded-extern (param $c i32) (param $x (ref extern)) (result i32)
  (if (result i32) (local.get $c)
   (then (string.measure_wtf16 (local.get $x)))
   (else (i32.const 0))
  )
 )

 ;; 20. Shared-array array.store must prevent NoSync on callees so calls to a
 ;; helper writing a shared array are NOT hoisted/reordered across sync points.
 (func $write-shared-array (param $a (ref $sbytes)) (param $v i32)
  (i32.store (type $sbytes) (local.get $a) (i32.const 0) (local.get $v))
 )
 ;; CHECK:      (func $call-write-shared-array-loop
 ;; CHECK:       (loop $
 ;; CHECK:        (call $write-shared-array
 (func $call-write-shared-array-loop (param $a (ref $sbytes)) (param $n i32)
  (local $i i32)
  (block $done
   (loop $lp
    (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
    (call $write-shared-array (local.get $a) (local.get $i))
    (local.set $i (i32.add (local.get $i) (i32.const 1)))
    (br $lp)
   )
  )
 )

 ;; 23. Composite namedOpaqueFuncs keys must not collide when Wasm identifiers
 ;; contain ':' (e.g. memory.copy $a:b $c vs memory.copy $a $b:c).
 ;; CHECK:      (func $mem-copy-colon-names
 ;; CHECK:       (memory.copy $a:b $c
 ;; CHECK:       (memory.copy $a $b:c
 (func $mem-copy-colon-names (export "mem_copy_colon_names") (param $n i32)
  (memory.copy $a:b $c (i32.const 0) (i32.const 0) (local.get $n))
  (memory.copy $a $b:c (i32.const 0) (i32.const 0) (local.get $n))
 )

 ;; 25. Callees executing `pause` must omit NoSync and use unknown() memory
 ;; effects so calls to spin-wait pause helpers are NOT deleted.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $spin-pause
 (func $spin-pause
  (pause)
 )
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $call-spin-pause
 ;; CHECK:       (call $spin-pause)
 (func $call-spin-pause (export "call_spin_pause")
  (call $spin-pause)
 )
)
