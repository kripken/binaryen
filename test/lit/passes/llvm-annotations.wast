;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --all-features --llvm -S -o - | filecheck %s
;; RUN: wasm-opt %s --all-features --traps-never-happen --llvm -S -o - | filecheck %s --check-prefix=TNH
;; RUN: wasm-opt %s --all-features --llvm --vacuum -S -o - | filecheck %s --check-prefix=VAC
;; RUN: wasm-opt %s --all-features --fuzz-exec --llvm --vacuum -o /dev/null

(module
 (type $pair (struct (field $a (mut i32)) (field $b (mut i32))))
 (type $box (struct (field $inner (mut (ref null $pair)))))
 (type $arr_i32 (array (mut i32)))
 (memory $mem 1 10)
 (global $g_mut (mut i32) (i32.const 0))
 (tag $exn (param i32))

 ;; 1. Fresh struct constructor using struct.set on a newly allocated struct:
 ;;    removableIfUnused even without -tnh!
 ;; CHECK:      (@binaryen.removable.if.unused)
 ;; CHECK-NEXT: (func $make-pair
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (func $make-pair
 (func $make-pair (export "make_pair") (param $a i32) (param $b i32) (result (ref $pair))
  (local $p (ref null $pair))
  (local.set $p (struct.new_default $pair))
  (struct.set $pair $a (local.get $p) (local.get $a))
  (struct.set $pair $b (local.get $p) (local.get $b))
  (ref.as_non_null (local.get $p))
 )

 ;; 2. Dropping a call to $make-pair is eliminated by --vacuum thanks to the
 ;;    annotation inferred by --llvm!
 ;; VAC:      (func $drop-make-pair
 ;; VAC-NOT:   call $make-pair
 ;; VAC:       (i32.const 7)
 (func $drop-make-pair (export "drop_make_pair") (param $x i32) (result i32)
  (drop (call $make-pair (local.get $x) (i32.const 1)))
  (i32.const 7)
 )

 ;; 3. Fresh array populated in a finite loop: removableIfUnused under -tnh
 ;;    (without -tnh, array.set may trap out-of-bounds).
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $make-array
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (func $make-array
 (func $make-array (export "make_array") (param $n i32) (result (ref $arr_i32))
  (local $arr (ref $arr_i32))
  (local $i i32)
  (local.set $arr (array.new_default $arr_i32 (local.get $n)))
  (block $done
   (loop $lp
    (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
    (array.set $arr_i32 (local.get $arr) (local.get $i) (local.get $i))
    (local.set $i (i32.add (local.get $i) (i32.const 1)))
    (br $lp)
   )
  )
  (local.get $arr)
 )

 ;; 4. Pure scalar function: removableIfUnused even without -tnh.
 ;; CHECK:      (@binaryen.removable.if.unused)
 ;; CHECK-NEXT: (func $pure-add
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (func $pure-add
 (func $pure-add (export "pure_add") (param $x i32) (param $y i32) (result i32)
  (i32.add (local.get $x) (local.get $y))
 )

 ;; 5. Potentially-trapping integer division: NOT removableIfUnused without
 ;;    -tnh, YES under -tnh.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $may-div-trap
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (func $may-div-trap
 (func $may-div-trap (export "may_div_trap") (param $x i32) (param $y i32) (result i32)
  (i32.div_s (local.get $x) (local.get $y))
 )

 ;; 6. Mutating a caller-passed struct: MUST NOT be removableIfUnused.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $mutates-param
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH:        (func $mutates-param
 (func $mutates-param (export "mutates_param") (param $p (ref $pair)) (result i32)
  (struct.set $pair $a (local.get $p) (i32.const 42))
  (i32.const 1)
 )

 ;; 7. Mutating a nested ref loaded out of a fresh wrapper struct: MUST NOT be
 ;;    removableIfUnused (inner came from parameter!).
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $mutates-param-via-fresh
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH:        (func $mutates-param-via-fresh
 (func $mutates-param-via-fresh (export "mutates_param_via_fresh") (param $p (ref $pair)) (result (ref $box))
  (local $b (ref $box))
  (local.set $b (struct.new $box (local.get $p)))
  (struct.set $pair $a (ref.as_non_null (struct.get $box $inner (local.get $b))) (i32.const 9))
  (local.get $b)
 )

 ;; 8. Writing a mutable global: MUST NOT be removableIfUnused.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $writes-global
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH:        (func $writes-global
 (func $writes-global (export "writes_global") (param $x i32) (result i32)
  (global.set $g_mut (local.get $x))
  (local.get $x)
 )

 ;; 9. Writing linear memory: MUST NOT be removableIfUnused.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $writes-mem
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH:        (func $writes-mem
 (func $writes-mem (export "writes_mem") (param $p i32) (param $v i32) (result i32)
  (i32.store (local.get $p) (local.get $v))
  (local.get $v)
 )

 ;; 10. Throwing an exception: MUST NOT be removableIfUnused even under -tnh!
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $may-throw
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH:        (func $may-throw
 (func $may-throw (export "may_throw") (param $c i32) (result i32)
  (if (local.get $c)
   (then (throw $exn (i32.const 1)))
  )
  (i32.const 0)
 )

 ;; 11. Potentially infinite loop: MUST NOT be removableIfUnused even under -tnh!
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (func $may-hang
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH:        (func $may-hang
 (func $may-hang (export "may_hang") (param $x i32) (result i32)
  (loop $lp
   (br_if $lp (i32.ne (local.get $x) (i32.const 0)))
  )
  (i32.const 0)
 )
)
