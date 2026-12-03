;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --llvm -S -o - | filecheck %s

(module
 ;; CHECK:      (func $id (param $x i32) (result i32)
 ;; CHECK-NEXT:  (local.get $x)
 ;; CHECK-NEXT: )
 (func $id (param $x i32) (result i32)
  (local.get $x)
 )
)
