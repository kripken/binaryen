;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --llvm -S -o - | filecheck %s
;; RUN: wasm-opt %s --fuzz-exec --llvm -o /dev/null

(module
 ;; Closed-form loop: sum 1 n times -> O(1) select (no loop!)
 ;; CHECK:      (func $loop-count (param $0 i32) (result i32)
 ;; CHECK-NOT:  (loop
 ;; CHECK:      (select
 (func $loop-count (export "loop_count") (param $n i32) (result i32)
  (local $i i32)
  (local $s i32)
  (block $done
   (loop $loop
    (br_if $done (i32.ge_s (local.get $i) (local.get $n)))
    (local.set $s (i32.add (local.get $s) (i32.const 1)))
    (local.set $i (i32.add (local.get $i) (i32.const 1)))
    (br $loop)
   )
  )
  (local.get $s)
 )

 ;; Closed-form arithmetic sum: 0 + 1 + ... + (n - 1) -> O(1) formula (no loop!)
 ;; CHECK:      (func $loop-sum (param $0 i32) (result i32)
 ;; CHECK-NOT:  (loop
 ;; CHECK:      (i64.mul
 (func $loop-sum (export "loop_sum") (param $n i32) (result i32)
  (local $i i32)
  (local $s i32)
  (block $done
   (loop $loop
    (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
    (local.set $s (i32.add (local.get $s) (local.get $i)))
    (local.set $i (i32.add (local.get $i) (i32.const 1)))
    (br $loop)
   )
  )
  (local.get $s)
 )

 ;; PHI swap cycle: swap a and b on each iteration.
 ;; CHECK:      (func $phi-swap (param $0 i32) (param $1 i32) (param $2 i32) (result i32)
 ;; CHECK:      (loop
 (func $phi-swap (export "phi_swap") (param $n i32) (param $a i32) (param $b i32) (result i32)
  (local $t i32)
  (block $done
   (loop $loop
    (br_if $done (i32.le_s (local.get $n) (i32.const 0)))
    (local.set $t (local.get $a))
    (local.set $a (local.get $b))
    (local.set $b (local.get $t))
    (local.set $n (i32.sub (local.get $n) (i32.const 1)))
    (br $loop)
   )
  )
  (local.get $a)
 )

 ;; Exact Wasm rem_s(INT_MIN, -1) == 0 (never traps, never UB!).
 ;; CHECK:      (func $rem-s-intmin (result i32)
 ;; CHECK-NEXT:  (i32.const 0)
 ;; CHECK-NEXT: )
 (func $rem-s-intmin (export "rem_s_intmin") (result i32)
  (i32.rem_s (i32.const -2147483648) (i32.const -1))
 )

 ;; Shift amount >= 32 wraps modulo 32 in Wasm.
 ;; CHECK:      (func $shift-wrap (param $0 i32) (result i32)
 ;; CHECK-NEXT:  (i32.shl
 ;; CHECK-NEXT:   (local.get $0)
 ;; CHECK-NEXT:   (i32.const 2)
 ;; CHECK-NEXT:  )
 ;; CHECK-NEXT: )
 (func $shift-wrap (export "shift_wrap") (param $x i32) (result i32)
  (i32.shl (local.get $x) (i32.const 34))
 )

 ;; Infinite loop must be preserved (no mustprogress UB).
 ;; CHECK:      (func $inf-loop (param $0 i32) (result i32)
 ;; CHECK:      (loop
 ;; CHECK:      (i32.const 42)
 (func $inf-loop (export "inf_loop") (param $x i32) (result i32)
  (block $done
   (loop $loop
    (br_if $done (i32.eqz (local.get $x)))
    (br $loop)
   )
  )
  (i32.const 42)
 )

 ;; Div by known non-zero eliminates guard.
 ;; CHECK:      (func $div-nonzero (param $0 i32) (param $1 i32) (result i32)
 ;; CHECK-NEXT:  (i32.div_u
 ;; CHECK-NEXT:   (local.get $0)
 ;; CHECK-NEXT:   (i32.or
 ;; CHECK-NEXT:    (local.get $1)
 ;; CHECK-NEXT:    (i32.const 1)
 ;; CHECK-NEXT:   )
 ;; CHECK-NEXT:  )
 ;; CHECK-NEXT: )
 (func $div-nonzero (export "div_nonzero") (param $x i32) (param $y i32) (result i32)
  (i32.div_u (local.get $x) (i32.or (local.get $y) (i32.const 1)))
 )

 ;; Sparse if-chain that LLVM converts into a sparse switch: must NOT blow up
 ;; into a giant br_table!
 ;; CHECK:      (func $sparse-switch (param $0 i32) (result i32)
 ;; CHECK-NOT:  br_table
 (func $sparse-switch (export "sparse_switch") (param $x i32) (result i32)
  (if (result i32) (i32.eq (local.get $x) (i32.const 100000))
   (then (i32.const 11))
   (else
    (if (result i32) (i32.eq (local.get $x) (i32.const 200000))
     (then (i32.const 22))
     (else
      (if (result i32) (i32.eq (local.get $x) (i32.const 300000))
       (then (i32.const 33))
       (else
        (if (result i32) (i32.eq (local.get $x) (i32.const 400000))
         (then (i32.const 44))
         (else
          (if (result i32) (i32.eq (local.get $x) (i32.const 500000))
           (then (i32.const 55))
           (else (i32.const 99))
          )
         )
        )
       )
      )
     )
    )
   )
  )
 )

 ;; Float min/max/nearest with NaN and -0.0 semantics (double neg folds away).
 ;; CHECK:      (func $float-ops (param $0 f32) (param $1 f32) (result f32)
 ;; CHECK-NEXT:  (f32.nearest
 ;; CHECK-NEXT:   (f32.min
 ;; CHECK-NEXT:    (local.get $0)
 ;; CHECK-NEXT:    (local.get $1)
 ;; CHECK-NEXT:   )
 ;; CHECK-NEXT:  )
 ;; CHECK-NEXT: )
 (func $float-ops (export "float_ops") (param $a f32) (param $b f32) (result f32)
  (f32.nearest (f32.min (f32.neg (f32.neg (local.get $a))) (local.get $b)))
 )

 ;; Signed 64-bit multiplication overflow check that LLVM turns into
 ;; @llvm.smul.with.overflow.i64: must produce a valid expression tree with no
 ;; reused AST nodes.
 ;; CHECK:      (func $smul64-overflow (param $0 i64) (param $1 i64) (result i64)
 (func $smul64-overflow (export "smul64_overflow") (param $a i64) (param $b i64) (result i64)
  (local $p i64)
  (if (i64.eq (local.get $a) (i64.const -9223372036854775808))
   (then (if (i64.eq (local.get $b) (i64.const -1)) (then (return (i64.const -1)))))
  )
  (if (i64.ne (local.get $b) (i64.const 0))
   (then
    (local.set $p (i64.mul (local.get $a) (local.get $b)))
    (if (i64.ne (i64.div_s (local.get $p) (local.get $b)) (local.get $a))
     (then (return (i64.const -1)))
    )
    (return (local.get $p))
   )
  )
  (i64.const 0)
 )

 ;; LLVM canonicalizes (select 0 -1 cond) into `sext i1 !cond to i32`: lift to
 ;; (i32.sub 0 ...) instead of two shifts (shl 31 / shr_s 31).
 ;; CHECK:      (func $sext-i1-mask (param $0 i32) (param $1 i32) (result i32)
 ;; CHECK-NOT:   i32.shl
 ;; CHECK-NOT:   i32.shr_s
 ;; CHECK:       (i32.sub
 ;; CHECK-NEXT:   (i32.const 0)
 (func $sext-i1-mask (export "sext_i1_mask") (param $a i32) (param $b i32) (result i32)
  (select
   (i32.const 0)
   (i32.const -1)
   (i32.eq (local.get $a) (local.get $b))
  )
 )

 ;; LLVM canonicalizes NaN checks into `fcmp uno/ord x, 0.0`: lift directly to
 ;; a single `f64.ne x x` / `f64.eq x x` without comparing 0.0 to 0.0.
 ;; CHECK:      (func $fcmp-uno-const (param $0 f64) (result i32)
 ;; CHECK-NOT:   i32.or
 ;; CHECK-NEXT:  (f64.ne
 ;; CHECK-NEXT:   (local.get $0)
 ;; CHECK-NEXT:   (local.get $0)
 ;; CHECK-NEXT:  )
 ;; CHECK-NEXT: )
 (func $fcmp-uno-const (export "fcmp_uno_const") (param $x f64) (result i32)
  (if (result i32) (f64.ne (local.get $x) (local.get $x))
   (then (i32.const 1))
   (else (f64.ne (local.get $x) (local.get $x)))
  )
 )

 ;; Bottom-tested leaf loop whose backedge PHIs are dead on exit: branch
 ;; inversion, backedge PHI hoisting, and deferred ICmp lowering remove all edge
 ;; copies from the backedge so `(then ...)` contains only `(br $loop)` (which
 ;; `-O3` / `--remove-unused-brs` collapses directly to a single `br_if`).
 ;; CHECK:      (func $bottom-tested-single-br-if (param $0 i32) (result i32)
 ;; CHECK:       (loop $shape$1$continue
 ;; CHECK:        (if
 ;; CHECK-NEXT:    (i32.ne
 ;; CHECK:         (then
 ;; CHECK-NEXT:     (br $shape$1$continue)
 ;; CHECK-NEXT:    )
 ;; CHECK-NEXT:   )
 (func $bottom-tested-single-br-if (export "bottom_tested_single_br_if") (param $n i32) (result i32)
  (local $i i32)
  (local $old i32)
  (local $acc i32)
  (local.set $acc (i32.const 1))
  (loop $lp
   (local.set $i (i32.add (local.tee $old (local.get $i)) (i32.const 1)))
   (local.set $acc
    (i32.xor
     (i32.rotl (local.get $acc) (i32.const 3))
     (local.get $old)
    )
   )
   (br_if $lp (i32.ne (local.get $old) (local.get $n)))
  )
  (local.get $acc)
 )

 ;; Loop latch containing a Wasm call where the branch condition reads the old
 ;; induction variable (updated by a non-Add/Sub step, so early IV update does
 ;; not apply): protect the condition operand instead of emitting a speculative
 ;; temp-save copy and update after the call.
 ;; CHECK:      (func $call-latch-protects-cond-phi (param $0 i32)
 ;; CHECK:       (loop $shape$2$continue
 ;; CHECK:        (call $loop-count
 ;; CHECK:        (if
 ;; CHECK-NEXT:    (local.get $0)
 ;; CHECK-NEXT:    (then
 ;; CHECK-NEXT:     (local.set $0
 ;; CHECK:          (br $shape$2$continue)
 (func $call-latch-protects-cond-phi (export "call_latch_protects_cond_phi") (param $n i32)
  (local $old i32)
  (if (i32.gt_s (local.get $n) (i32.const 0))
   (then
    (loop $lp
     (local.set $n (i32.shr_u (local.tee $old (local.get $n)) (i32.const 1)))
     (drop (call $loop-count (local.get $old)))
     (br_if $lp (local.get $old))
    )
   )
  )
 )

 ;; Single-backedge loop with an Add/Sub IV step where the old value is used
 ;; across a call and in the backedge condition: early in-place IV update
 ;; computes the step at the top of the loop via local.tee, eliminating any
 ;; backedge copy.
 ;; CHECK:      (func $early-iv-update-top-of-loop (param $0 i32)
 ;; CHECK:       (loop $shape$2$continue
 ;; CHECK-NEXT:   (local.set $0
 ;; CHECK-NEXT:    (i32.sub
 ;; CHECK-NEXT:     (local.tee $1
 ;; CHECK-NEXT:      (local.get $0)
 ;; CHECK-NEXT:     )
 ;; CHECK-NEXT:     (i32.const 1)
 ;; CHECK-NEXT:    )
 ;; CHECK-NEXT:   )
 ;; CHECK:        (call $loop-count
 ;; CHECK:        (if
 ;; CHECK-NEXT:    (local.get $1)
 ;; CHECK-NEXT:    (then
 ;; CHECK-NEXT:     (br $shape$2$continue)
 (func $early-iv-update-top-of-loop (export "early_iv_update_top_of_loop") (param $n i32)
  (local $old i32)
  (if (i32.gt_s (local.get $n) (i32.const 0))
   (then
    (loop $lp
     (local.set $n (i32.sub (local.tee $old (local.get $n)) (i32.const 1)))
     (drop (call $loop-count (local.get $old)))
     (br_if $lp (local.get $old))
    )
   )
  )
 )

 ;; Mixed dead-on-exit and live-on-exit backedge PHIs (including a live-on-exit
 ;; swap cycle that depends on a dead-on-exit PHI): must preserve exact results.
 ;; CHECK:      (func $mixed-backedge-phis (param $0 i32) (param $1 i32) (param $2 i32) (result i32)
 ;; CHECK:       (loop
 (func $mixed-backedge-phis (export "mixed_backedge_phis") (param $n i32) (param $a i32) (param $b i32) (result i32)
  (local $i i32)
  (local $old i32)
  (local $dead i32)
  (local $tmp i32)
  (local.set $dead (i32.const 7))
  (loop $lp
   (local.set $i (i32.add (local.tee $old (local.get $i)) (i32.const 1)))
   (local.set $tmp (i32.xor (local.get $a) (local.get $dead)))
   (local.set $a (local.get $b))
   (local.set $b (local.get $tmp))
   (local.set $dead (i32.add (local.get $dead) (local.get $old)))
   (br_if $lp (i32.lt_u (local.get $old) (local.get $n)))
  )
  (i32.sub (local.get $a) (local.get $b))
 )
)
