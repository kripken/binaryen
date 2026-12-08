;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --all-features --llvm --pass-arg=llvm-always-lift@1 -S -o - | filecheck %s
;; RUN: wasm-opt %s --all-features --traps-never-happen --llvm --pass-arg=llvm-always-lift@1 -S -o - | filecheck %s --check-prefix=TNH
;; RUN: wasm-opt %s --all-features --closed-world --llvm --pass-arg=llvm-always-lift@1 -S -o - | filecheck %s --check-prefix=CW
;; RUN: wasm-opt %s --all-features --fuzz-exec --llvm --pass-arg=llvm-always-lift@1 -o /dev/null

(module
 (type $box (struct (field (mut i32))))
 (memory $mem 1 2)
 (global $g (mut i32) (i32.const 0))

 ;; 1. FP16 loads and stores (bytes == 2, type == f32) must NOT be miscompiled
 ;; into 4-byte f32.load / f32.store.
 ;; CHECK-LABEL: (func $fp16-load-store
 ;; CHECK:        (f32.store_f16
 ;; CHECK:        (f32.load_f16
 ;; TNH-LABEL:   (func $fp16-load-store
 ;; TNH:          (f32.store_f16
 ;; TNH:          (f32.load_f16
 ;; CW-LABEL:    (func $fp16-load-store
 ;; CW:           (f32.store_f16
 ;; CW:           (f32.load_f16
 (func $fp16-load-store (export "fp16_load_store") (param $p i32) (param $v f32) (result f32)
  (f32.store_f16 $mem (local.get $p) (local.get $v))
  (f32.load_f16 $mem (local.get $p))
 )

 ;; 2. Under --traps-never-happen, a guarded trapping trunc must NOT be
 ;; speculated as a trapping trunc into a select (must become trunc_sat or stay
 ;; guarded).
 ;; CHECK-LABEL: (func $guarded-trunc-no-speculate-trap
 ;; CHECK:        (if (result i32)
 ;; CHECK:         (i32.trunc_f32_s
 ;; TNH-LABEL:   (func $guarded-trunc-no-speculate-trap
 ;; TNH-NOT:      i32.trunc_f32_s
 ;; TNH:          (i32.trunc_sat_f32_s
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
 ;; CHECK-LABEL: (func $return-call-preserves-gc-store
 ;; CHECK:        (struct.set $box 0
 ;; CHECK:        (return_call $pure-id-box
 (func $return-call-preserves-gc-store (result (ref $box))
  (local $b (ref $box))
  (local.set $b (struct.new $box (i32.const 1)))
  (struct.set $box 0 (local.get $b) (i32.const 42))
  (return_call $pure-id-box (local.get $b))
 )
 (func $test-return-call-gc (export "test_return_call_gc") (result i32)
  (struct.get $box 0 (call $return-call-preserves-gc-store))
 )
 ;; CHECK-LABEL: (func $return-call-preserves-global-store
 ;; CHECK:        (global.set $g
 ;; CHECK:         (i32.const 42)
 ;; CHECK:        (return_call $pure-zero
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
)
