;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --all-features --llvm -S -o - | filecheck %s
;; RUN: wasm-opt %s --all-features --fuzz-exec --llvm -o /dev/null
;; RUN: wasm-opt %s --all-features --traps-never-happen --fuzz-exec --llvm -o /dev/null

(module
 (type $Box (struct (field $val (mut i32))))
 (tag $exn (param i32))

 ;; Pure-except-throws helper (GlobalEffects marks memory(none), !NoUnwind).
 (func $maybe_throw (param $c i32)
  (if (local.get $c)
   (then (throw $exn (i32.const 77)))
  )
 )

 ;; 1. Loop inside try_table collapses to closed form while keeping try_table.
 ;; CHECK:      (func $loop-in-try-table (
 ;; CHECK:       (try_table (catch $exn $caught)
 ;; CHECK-NOT:   (loop
 ;; CHECK:       (call $maybe_throw
 ;; CHECK:       (i32.mul
 (func $loop-in-try-table (export "loop_in_try_table") (param $n i32) (param $do_throw i32) (result i32)
  (local $i i32)
  (local $sum i32)
  (block $caught (result i32)
   (try_table (catch $exn $caught)
    (call $maybe_throw (local.get $do_throw))
    (local.set $n (i32.and (local.get $n) (i32.const 15)))
    (loop $L
     (local.set $sum (i32.add (local.get $sum) (i32.const 3)))
     (local.set $i (i32.add (local.get $i) (i32.const 1)))
     (br_if $L (i32.lt_s (local.get $i) (local.get $n)))
    )
    (return (local.get $sum))
   )
   (return (i32.const -1))
  )
 )

 ;; 2. Catch-live local MUST remain stored before a throwing call (not DSE'd by
 ;;    the subsequent overwrite), while redundant writes before the call fold.
 ;; CHECK:      (func $catch-live-local (
 ;; CHECK:       (try_table (catch $exn $caught)
 ;; CHECK:        (local.set $1
 ;; CHECK:         (i32.add
 ;; CHECK:          (i32.shl
 ;; CHECK:           (local.get $0)
 ;; CHECK:           (i32.const 1)
 ;; CHECK:          )
 ;; CHECK:          (i32.const 21)
 ;; CHECK:         )
 ;; CHECK:        )
 ;; CHECK:        (call $maybe_throw
 ;; CHECK:        (return
 ;; CHECK:         (i32.const 999)
 ;; CHECK:        )
 (func $catch-live-local (export "catch_live_local") (param $c i32) (result i32)
  (local $x i32)
  (local $tmp i32)
  (i32.add
   (block $caught (result i32)
    (try_table (catch $exn $caught)
     (local.set $x (i32.add (local.get $c) (i32.const 10)))
     (local.set $tmp (i32.mul (local.get $x) (i32.const 2)))
     (local.set $x (i32.add (local.get $tmp) (i32.const 1)))
     (call $maybe_throw (local.get $c))
     (local.set $x (i32.const 999))
     (return (local.get $x))
    )
    (return (i32.const -1))
   )
   (local.get $x)
  )
 )

 ;; 3. Outer branch with payload + outer label named $block$0$break (verifies
 ;;    Relooper label sanitization prevents shadowing).
 ;; CHECK:      (func $outer-br-collision (
 ;; CHECK:       (block $__orig_block$0$break (result i32)
 ;; CHECK:        (try_table (catch $exn $caught)
 ;; CHECK:         (br $__orig_block$0$break
 ;; CHECK:          (i32.or
 ;; CHECK:           (i32.shl
 (func $outer-br-collision (export "outer_br_collision") (param $x i32) (param $c i32) (result i32)
  (block $block$0$break (result i32)
   (i32.add
    (block $caught (result i32)
     (try_table (catch $exn $caught)
      (if (i32.gt_s (local.get $x) (i32.const 5))
       (then
        (call $maybe_throw (local.get $c))
        (br $block$0$break (i32.add (i32.mul (local.get $x) (i32.const 2)) (i32.const 1)))
       )
      )
      (br $block$0$break (i32.sub (local.get $x) (i32.const 10)))
     )
     (i32.const -1)
    )
    (i32.const 1000)
   )
  )
 )

 ;; 4. Non-nullable GC local initialized in a contiguous Block::list slice
 ;;    before try_table and read inside and after try_table.
 ;; CHECK:      (func $nonnull-block-slice (
 ;; CHECK:       (struct.new $Box
 ;; CHECK:        (local.tee $0
 ;; CHECK:         (i32.add
 ;; CHECK:          (local.get $0)
 ;; CHECK:          (i32.const 6)
 ;; CHECK:         )
 ;; CHECK:        )
 ;; CHECK:       )
 ;; CHECK:       (try_table (catch $exn $caught)
 (func $nonnull-block-slice (export "nonnull_block_slice") (param $x i32) (param $c i32) (result i32)
  (local $b (ref $Box))
  (local $acc i32)
  (local.set $acc (i32.add (local.get $x) (i32.const 1)))
  (local.set $acc (i32.add (local.get $acc) (i32.const 2)))
  (local.set $acc (i32.add (local.get $acc) (i32.const 3)))
  (local.set $b (struct.new $Box (local.get $acc)))
  (local.set $acc (i32.add (local.get $acc) (struct.get $Box $val (local.get $b))))
  (block $done
   (drop
    (block $caught (result i32)
     (try_table (catch $exn $caught)
      (call $maybe_throw (local.get $c))
      (struct.set $Box $val (local.get $b) (i32.add (struct.get $Box $val (local.get $b)) (i32.const 7)))
      (br $done)
     )
     (i32.const 0)
    )
   )
   (struct.set $Box $val (local.get $b) (i32.const 50))
  )
  (i32.add (local.get $acc) (struct.get $Box $val (local.get $b)))
 )

 ;; 5. Enclosing loop named $shape$0$continue wrapping try_table: catch
 ;;    continues the loop, reading a local updated inside try_table.
 ;; CHECK:      (func $loop-around-try-table (
 ;; CHECK:       (loop $__orig_shape$0$continue
 ;; CHECK:        (try_table (catch_all $caught)
 ;; CHECK:         (i32.const 15)
 ;; CHECK:         (call $maybe_throw
 (func $loop-around-try-table (export "loop_around_try_table") (param $n i32) (result i32)
  (local $i i32)
  (local $acc i32)
  (local.set $n (i32.and (local.get $n) (i32.const 7)))
  (loop $shape$0$continue
   (block $caught
    (try_table (catch_all $caught)
     (local.set $acc (i32.add (local.get $acc) (i32.const 10)))
     (local.set $acc (i32.add (local.get $acc) (i32.const 5)))
     (call $maybe_throw (i32.and (local.get $i) (i32.const 1)))
     (local.set $acc (i32.add (local.get $acc) (i32.const 100)))
    )
   )
   (local.set $i (i32.add (local.get $i) (i32.const 1)))
   (br_if $shape$0$continue (i32.lt_s (local.get $i) (local.get $n)))
  )
  (local.get $acc)
 )

 ;; 6. Nested try_tables optimize both inner and outer EH-free regions.
 ;; CHECK:      (func $nested-try-table (
 ;; CHECK:       (try_table (catch $exn $outer_c)
 ;; CHECK:        (try_table (result i32) (catch $exn $inner_c)
 (func $nested-try-table (export "nested_try_table") (param $a i32) (param $b i32) (result i32)
  (local $x i32)
  (i32.add
   (block $outer_c (result i32)
    (try_table (catch $exn $outer_c)
     (local.set $x (i32.add (i32.mul (local.get $a) (i32.const 3)) (i32.const 1)))
     (drop
      (block $inner_c (result i32)
       (try_table (result i32) (catch $exn $inner_c)
        (local.set $x (i32.add (local.get $x) (i32.const 2)))
        (call $maybe_throw (local.get $a))
        (local.set $x (i32.add (local.get $x) (i32.const 4)))
        (i32.const 0)
       )
      )
     )
     (call $maybe_throw (local.get $b))
     (local.set $x (i32.add (local.get $x) (i32.const 8)))
     (return (local.get $x))
    )
    (return (i32.const -1))
   )
   (local.get $x)
  )
 )

 ;; 7. Multi-value (tuple) try_table body and outer branch payload.
 ;; CHECK:      (func $multivalue-try-table (
 ;; CHECK:       (try_table (type $2) (result i32 i32) (catch $exn $c)
 ;; CHECK:        (br $outer
 ;; CHECK:         (tuple.make 2
 ;; CHECK:          (i32.shl
 (func $multivalue-try-table (export "multivalue_try_table") (param $a i32) (param $b i32) (result i32)
  (local $t (tuple i32 i32))
  (local $x i32)
  (local.set $t
   (block $outer (result i32 i32)
    (block $c (result i32)
     (try_table (result i32 i32) (catch $exn $c)
      (local.set $x (i32.add (local.get $a) (i32.const 5)))
      (call $maybe_throw (local.get $a))
      (if (i32.and (local.get $b) (i32.const 1))
       (then (br $outer (tuple.make 2 (i32.mul (local.get $x) (i32.const 2)) (local.get $b))))
      )
      (tuple.make 2 (i32.add (local.get $x) (local.get $b)) (i32.sub (local.get $a) (local.get $b)))
     )
     (br $outer)
    )
    (tuple.make 2 (local.get $x))
   )
  )
  (i32.add (tuple.extract 2 0 (local.get $t)) (tuple.extract 2 1 (local.get $t)))
 )

 ;; 8. Legacy try is still skipped (left untouched).
 ;; CHECK:      (func $skip-legacy-try (
 ;; CHECK:       (try
 ;; CHECK:        (i32.add
 ;; CHECK:         (local.get $x)
 ;; CHECK:         (i32.const 0)
 (func $skip-legacy-try (export "skip_legacy_try") (param $x i32) (result i32)
  (local $i i32)
  (local $sum i32)
  (try (result i32)
   (do
    (call $maybe_throw (local.get $x))
    (loop $L
     (local.set $sum (i32.add (local.get $sum) (i32.const 3)))
     (local.set $i (i32.add (local.get $i) (i32.const 1)))
     (br_if $L (i32.lt_s (local.get $i) (i32.and (local.get $x) (i32.const 7))))
    )
    (i32.add (local.get $x) (i32.const 0))
   )
   (catch $exn
    (drop (pop i32))
    (i32.const -1)
   )
  )
 )
)
