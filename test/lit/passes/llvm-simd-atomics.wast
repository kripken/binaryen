;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --all-features --llvm -S -o - | filecheck %s
;; RUN: wasm-opt %s --all-features --fuzz-exec --llvm -o /dev/null

(module
 (memory $mem 1 10)
 (memory $shared_mem 1 10 shared)

 ;; 1. SIMD constant folding + lane extract elimination!
 ;; CHECK:      (func $simd-const-fold (
 ;; CHECK-NEXT:  (i32.const 42)
 (func $simd-const-fold (export "simd_const_fold") (result i32)
  (i32x4.extract_lane 2
   (i32x4.add
    (v128.const i32x4 1 2 10 4)
    (v128.const i32x4 5 6 32 8)
   )
  )
 )

 ;; 2. SIMD splat + extract lane folds straight to the input parameter!
 ;; CHECK:      (func $simd-splat-extract (
 ;; CHECK-NEXT:  (local.get $0)
 (func $simd-splat-extract (export "simd_splat_extract") (param $x i32) (result i32)
  (i32x4.extract_lane 3 (i32x4.splat (local.get $x)))
 )

 ;; 3. SIMD replace_lane + extract_lane on the same lane forwards directly!
 ;; CHECK:      (func $simd-replace-extract (
 ;; CHECK-NEXT:  (local.get $1)
 (func $simd-replace-extract (export "simd_replace_extract") (param $v v128) (param $x i32) (result i32)
  (i32x4.extract_lane 1 (i32x4.replace_lane 1 (local.get $v) (local.get $x)))
 )

 ;; 4. SIMD store-to-load forwarding in linear memory!
 ;; CHECK:      (func $simd-mem-fwd (
 ;; CHECK-NOT:   v128.load
 ;; CHECK:       (v128.store
 ;; CHECK:       (local.get $1)
 (func $simd-mem-fwd (export "simd_mem_fwd") (param $p i32) (param $v v128) (result v128)
  (v128.store $mem (local.get $p) (local.get $v))
  (v128.load $mem (local.get $p))
 )

 ;; 5. SIMD opaque op CSE (swizzle is memory(none) willreturn speculatable!).
 ;; CHECK:      (func $simd-opaque-cse (
 ;; CHECK:       (i8x16.shl
 ;; CHECK-NEXT:   (i8x16.swizzle
 ;; CHECK-NOT:    i8x16.swizzle
 (func $simd-opaque-cse (export "simd_opaque_cse") (param $a v128) (param $b v128) (result v128)
  (i8x16.add
   (i8x16.swizzle (local.get $a) (local.get $b))
   (i8x16.swizzle (local.get $a) (local.get $b))
  )
 )

 ;; 6. Shared memory atomics preserved while surrounding scalar math optimizes!
 ;; CHECK:      (func $atomic-rmw-opt (
 ;; CHECK:       (i32.atomic.rmw.add $shared_mem
 ;; CHECK:       (atomic.fence)
 (func $atomic-rmw-opt (export "atomic_rmw_opt") (param $p i32) (param $x i32) (result i32)
  (local $old i32)
  (local.set $old
   (i32.atomic.rmw.add $shared_mem (local.get $p) (i32.add (local.get $x) (i32.const 0)))
  )
  (atomic.fence)
  (i32.add (local.get $old) (i32.sub (local.get $x) (local.get $x)))
 )

 ;; 7. Wide arithmetic (i64.add128 / i64.mul_wide_u) CSE & dead-half elimination!
 ;; CHECK:      (func $wide-arith-cse (
 ;; CHECK:       (i64.mul_wide_u
 ;; CHECK-NOT:   i64.mul_wide_u
 ;; CHECK:       (i64.shl
 (func $wide-arith-cse (export "wide_arith_cse") (param $a i64) (param $b i64) (result i64)
  (i64.add
   (tuple.extract 2 1 (i64.mul_wide_u (local.get $a) (local.get $b)))
   (tuple.extract 2 1 (i64.mul_wide_u (local.get $a) (local.get $b)))
  )
 )
)
