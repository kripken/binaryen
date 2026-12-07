;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --enable-bulk-memory --enable-multimemory --enable-tail-call --llvm -S -o - | filecheck %s
;; RUN: wasm-opt %s --enable-bulk-memory --enable-multimemory --enable-tail-call --fuzz-exec --llvm -o /dev/null
;; RUN: wasm-opt %s --enable-bulk-memory --enable-multimemory --enable-tail-call --traps-never-happen --llvm -S -o - | filecheck %s --check-prefix=TNH

(module
 (type $i32_to_i32 (func (param i32) (result i32)))
 (memory $mem0 1 10)
 (memory $mem1 1 10)
 (table $tbl 1 funcref)
 (elem (i32.const 0) $pure_add)
 (global $g_mut (mut i32) (i32.const 10))
 (global $g_imm i32 (i32.const 77))

 ;; Pure helper function: GlobalEffects proves memory(none) so LLVM can CSE calls!
 (func $pure_add (type $i32_to_i32) (param $x i32) (result i32)
  (i32.add (local.get $x) (i32.const 5))
 )

 ;; Store-to-load forwarding across a mutable global store (disjoint TBAA!).
 ;; CHECK:      (func $mem-fwd-across-global
 ;; CHECK-NOT:   i32.load
 ;; CHECK:       (i32.store $mem0
 ;; CHECK:       (global.set $g_mut
 ;; CHECK:       (local.get $1)
 (func $mem-fwd-across-global (export "mem_fwd_across_global") (param $p i32) (param $v i32) (result i32)
  (i32.store $mem0 (local.get $p) (local.get $v))
  (global.set $g_mut (i32.const 123))
  (i32.load $mem0 (local.get $p))
 )

 ;; Mutable global forwarding across a linear memory store (disjoint TBAA!).
 ;; CHECK:      (func $global-fwd-across-mem
 ;; CHECK-NOT:   global.get
 ;; CHECK:       (global.set $g_mut
 ;; CHECK:       (i32.store $mem0
 ;; CHECK:       (local.get $1)
 (func $global-fwd-across-mem (export "global_fwd_across_mem") (param $p i32) (param $v i32) (result i32)
  (global.set $g_mut (local.get $v))
  (i32.store $mem0 (local.get $p) (i32.const 99))
  (global.get $g_mut)
 )

 ;; Immutable global constant folds directly.
 ;; CHECK:      (func $imm-global
 ;; CHECK-NOT:   global.get
 ;; CHECK:       (i32.const 80)
 (func $imm-global (export "imm_global") (param $x i32) (result i32)
  (i32.add (local.get $x) (i32.add (global.get $g_imm) (i32.const 3)))
 )

 ;; Multi-memory non-aliasing: store to mem1 does NOT clobber load from mem0.
 ;; CHECK:      (func $multi-mem-cse
 ;; CHECK:       (i32.load $mem0
 ;; CHECK:       (i32.store $mem1
 ;; CHECK-NOT:   i32.load
 ;; CHECK:       (i32.shl
 (func $multi-mem-cse (export "multi_mem_cse") (param $p i32) (result i32)
  (local $a i32)
  (local.set $a (i32.load $mem0 (local.get $p)))
  (i32.store $mem1 (local.get $p) (i32.const 55))
  (i32.add (local.get $a) (i32.load $mem0 (local.get $p)))
 )

 ;; Dead load preserves bounds-check trap in default mode, removed under TNH!
 ;; CHECK:      (func $dead-load (
 ;; CHECK:       (i32.load8_u $mem0 offset=15
 ;; CHECK:       (i32.const 7)
 ;; TNH:        (func $dead-load (
 ;; TNH-NEXT:    (i32.const 7)
 (func $dead-load (export "dead_load") (param $p i32) (result i32)
  (drop (i32.load $mem0 offset=12 (local.get $p)))
  (i32.const 7)
 )

 ;; Pure call CSE via GlobalEffects!
 ;; CHECK:      (func $pure-call-cse
 ;; CHECK:       (i32.shl
 ;; CHECK-NEXT:   (call $pure_add
 ;; CHECK-NOT:    (call $pure_add
 (func $pure-call-cse (export "pure_call_cse") (param $x i32) (result i32)
  (i32.add (call $pure_add (local.get $x)) (call $pure_add (local.get $x)))
 )

 ;; memory.size CSE across normal store (inaccessiblemem vs linear_mem!).
 ;; CHECK:      (func $mem-size-cse
 ;; CHECK:       (memory.size $mem0)
 ;; CHECK:       (i32.store $mem0
 ;; CHECK-NOT:   memory.size
 ;; CHECK:       (i32.shl
 (func $mem-size-cse (export "mem_size_cse") (param $p i32) (result i32)
  (local $s i32)
  (local.set $s (memory.size $mem0))
  (i32.store $mem0 (local.get $p) (i32.const 1))
  (i32.add (local.get $s) (memory.size $mem0))
 )

 ;; return_call preserved cleanly.
 ;; CHECK:      (func $tail-caller
 ;; CHECK-NEXT:  (return_call $pure_add
 ;; CHECK-NEXT:   (local.get $0)
 (func $tail-caller (export "tail_caller") (param $x i32) (result i32)
  (return_call $pure_add (i32.add (local.get $x) (i32.const 0)))
 )

 ;; Bulk memory fill + copy + indirect call.
 ;; CHECK:      (func $bulk-and-indirect
 ;; CHECK:       (memory.fill $mem0
 ;; CHECK:       (memory.copy $mem0 $mem0
 ;; CHECK:       (call_indirect (type $i32_to_i32)
 (func $bulk-and-indirect (export "bulk_and_indirect") (param $v i32) (result i32)
  (memory.fill $mem0 (i32.const 0) (local.get $v) (i32.const 16))
  (memory.copy $mem0 $mem0 (i32.const 32) (i32.const 0) (i32.const 16))
  (call_indirect $tbl (type $i32_to_i32)
   (i32.load8_u $mem0 (i32.const 32))
   (i32.const 0)
  )
 )

 ;; A global store before a potentially-trapping instruction (like trunc_f64_u)
 ;; MUST NOT be eliminated by DSE, because the host can catch the trap and
 ;; observe the global's updated value (whereas two consecutive stores before
 ;; the trap CAN be folded).
 ;; CHECK:      (func $no-dse-across-trap
 ;; CHECK-NOT:   (i32.const 99)
 ;; CHECK:       (global.set $g_mut
 ;; CHECK:        (i32.const 1)
 ;; CHECK:       )
 ;; CHECK:       (drop
 ;; CHECK:        (i64.trunc_f64_u
 ;; CHECK:       (global.set $g_mut
 ;; CHECK:        (i32.const 2)
 (func $no-dse-across-trap (export "no_dse_across_trap") (param $x f64)
  (global.set $g_mut (i32.const 99))
  (global.set $g_mut (i32.const 1))
  (drop (i64.trunc_f64_u (local.get $x)))
  (global.set $g_mut (i32.const 2))
 )

 (func $bump_global (param $d i32) (result i32)
  (global.set $g_mut (i32.add (global.get $g_mut) (local.get $d)))
  (global.get $g_mut)
 )

 ;; Jump-threading with BBDupThreshold=1 still threads correlated branches
 ;; through an empty/single-compare merge block, folding constants into each arm.
 ;; CHECK:      (func $jump-thread-correlated (param $0 i32) (result i32)
 ;; CHECK-NEXT:  (if (result i32)
 ;; CHECK-NEXT:   (local.get $0)
 ;; CHECK-NEXT:   (then
 ;; CHECK-NEXT:    (drop
 ;; CHECK-NEXT:     (call $bump_global
 ;; CHECK-NEXT:      (i32.const 1)
 ;; CHECK-NEXT:     )
 ;; CHECK-NEXT:    )
 ;; CHECK-NEXT:    (call $bump_global
 ;; CHECK-NEXT:     (i32.const 10)
 ;; CHECK-NEXT:    )
 ;; CHECK-NEXT:   )
 ;; CHECK-NEXT:   (else
 ;; CHECK-NEXT:    (drop
 ;; CHECK-NEXT:     (call $bump_global
 ;; CHECK-NEXT:      (i32.const 2)
 ;; CHECK-NEXT:     )
 ;; CHECK-NEXT:    )
 ;; CHECK-NEXT:    (i32.add
 ;; CHECK-NEXT:     (call $bump_global
 ;; CHECK-NEXT:      (i32.const 20)
 ;; CHECK-NEXT:     )
 ;; CHECK-NEXT:     (i32.const 1)
 ;; CHECK-NEXT:    )
 ;; CHECK-NEXT:   )
 ;; CHECK-NEXT:  )
 ;; CHECK-NEXT: )
 (func $jump-thread-correlated (export "jump_thread_correlated") (param $c i32) (result i32)
  (local $flag i32)
  (local $val i32)
  (if (local.get $c)
   (then
    (drop (call $bump_global (i32.const 1)))
    (local.set $flag (i32.const 1))
    (local.set $val (i32.const 10))
   )
   (else
    (drop (call $bump_global (i32.const 2)))
    (local.set $flag (i32.const 0))
    (local.set $val (i32.const 20))
   )
  )
  (if (result i32) (local.get $flag)
   (then (call $bump_global (local.get $val)))
   (else (i32.add (call $bump_global (local.get $val)) (i32.const 1)))
  )
 )

 ;; Jump-threading with BBDupThreshold=1 must NOT duplicate a call in a merge
 ;; block into both predecessors.
 ;; CHECK:      (func $jump-thread-no-dup-call
 ;; CHECK:       (i32.const 3)
 ;; CHECK-NOT:   (i32.const 3)
 ;; CHECK:       (i32.const 10)
 (func $jump-thread-no-dup-call (export "jump_thread_no_dup_call") (param $c i32) (result i32)
  (local $flag i32)
  (if (local.get $c)
   (then
    (global.set $g_mut (i32.const 1))
    (local.set $flag (i32.const 1))
   )
   (else
    (drop (call $bump_global (i32.const 2)))
    (local.set $flag (i32.const 0))
   )
  )
  (drop (call $bump_global (i32.const 3)))
  (if (result i32) (local.get $flag)
   (then (call $bump_global (i32.const 10)))
   (else
    (global.set $g_mut (i32.const 20))
    (i32.const 0)
   )
  )
 )

 ;; Regression test for isPhiLiveOnExit across decomposeMemPtr GEP chains:
 ;; a loop pointer PHI whose GEP is defined inside the loop and reused by a
 ;; load after the loop exit must NOT have its backedge update hoisted before
 ;; the exit branch (otherwise the post-loop load reads the incremented pointer).
 ;; CHECK:      (func $loop-exit-gep-phi-live (
 ;; CHECK:       (loop
 ;; CHECK:       (i32.load8_u
 (func $loop-exit-gep-phi-live (export "loop_exit_gep_phi_live") (param $n i32) (result i32)
  (local $p i32)
  (local $ch i32)
  (local $next i32)
  (local $count i32)
  (local $lim i32)
  (local.set $lim (i32.and (local.get $n) (i32.const 3)))
  (i32.store8 (i32.const 100) (i32.const 65))
  (i32.store8 (i32.const 101) (i32.const 66))
  (i32.store8 (i32.const 102) (i32.const 67))
  (i32.store8 (i32.const 103) (i32.const 68))
  (i32.store8 (i32.const 104) (i32.const 99))
  (local.set $p (i32.const 100))
  (loop $lp
   (local.set $ch (i32.load8_u (local.get $p)))
   (drop (call $bump_global (local.get $ch)))
   (local.set $next (i32.add (local.get $p) (i32.const 1)))
   (if (i32.lt_u (local.get $count) (local.get $lim))
    (then
     (local.set $count (i32.add (local.get $count) (i32.const 1)))
     (local.set $p (local.get $next))
     (br $lp)
    )
   )
  )
  ;; Reuses the GEP of $p from the loop header after exiting via the if-false
  ;; edge; must read byte at $p (100 + $lim), NOT at $next (100 + $lim + 1).
  (i32.add (local.get $ch) (i32.load8_u (local.get $p)))
 )
)
