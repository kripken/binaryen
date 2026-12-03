;; REQUIRES: llvm-opt
;; RUN: wasm-opt %s --all-features --llvm -S -o - | filecheck %s
;; RUN: wasm-opt %s --all-features --traps-never-happen --llvm -S -o - | filecheck %s --check-prefix=TNH
;; RUN: wasm-opt %s --all-features --llvm --vacuum -S -o - | filecheck %s --check-prefix=VAC
;; RUN: wasm-opt %s --all-features --llvm --local-cse -S -o - | filecheck %s --check-prefix=CSE
;; RUN: wasm-opt %s --all-features --fuzz-exec --llvm --vacuum --local-cse -o /dev/null

(module
 (type $pair (struct (field $a (mut i32)) (field $b (mut i32))))
 (type $imm_pair (struct (field $x i32) (field $y i32)))
 (type $box (struct (field $inner (mut (ref null $pair)))))
 (type $imm_box (struct (field $inner (ref $imm_pair))))
 (type $arr_i32 (array (mut i32)))
 (memory $mem 1 10)
 (global $g_mut (mut i32) (i32.const 0))
 (global $g_imm (ref $imm_pair) (struct.new $imm_pair (i32.const 10) (i32.const 20)))
 (tag $exn (param i32))

 ;; 1. Fresh struct constructor using struct.set on a newly allocated struct:
 ;;    removableIfUnused even without -tnh, but NOT idempotent (generative!).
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
 ;;    (without -tnh, array.set may trap out-of-bounds), NOT idempotent
 ;;    (generative!).
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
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

 ;; 4. Pure scalar function: BOTH removableIfUnused and idempotent.
 ;; CHECK:      (@binaryen.removable.if.unused)
 ;; CHECK-NEXT: (@binaryen.idempotent)
 ;; CHECK-NEXT: (func $pure-add
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (@binaryen.idempotent)
 ;; TNH-NEXT:   (func $pure-add
 (func $pure-add (export "pure_add") (param $x i32) (param $y i32) (result i32)
  (i32.add (local.get $x) (local.get $y))
 )

 ;; 5. Potentially-trapping pure scalar division: idempotent even without -tnh
 ;;    (if call 1 didn't trap, call 2 with the same args won't either), and
 ;;    removableIfUnused only under -tnh.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK:      (@binaryen.idempotent)
 ;; CHECK-NEXT: (func $may-div-trap
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (@binaryen.idempotent)
 ;; TNH-NEXT:   (func $may-div-trap
 (func $may-div-trap (export "may_div_trap") (param $x i32) (param $y i32) (result i32)
  (i32.div_s (local.get $x) (local.get $y))
 )

 ;; 6. Mutates a fresh temporary local array in a finite loop, then returns a
 ;;    scalar result: idempotent even though it writes to a fresh array!
 ;; CHECK:      (@binaryen.idempotent)
 ;; CHECK-NEXT: (func $temp-alloc-scalar
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (@binaryen.idempotent)
 ;; TNH-NEXT:   (func $temp-alloc-scalar
 (func $temp-alloc-scalar (export "temp_alloc_scalar") (param $n i32) (result i32)
  (local $arr (ref $arr_i32))
  (local $i i32)
  (local $sum i32)
  (local.set $arr (array.new_default $arr_i32 (i32.and (local.get $n) (i32.const 15))))
  (block $done
   (loop $lp
    (br_if $done (i32.ge_u (local.get $i) (array.len (local.get $arr))))
    (array.set $arr_i32 (local.get $arr) (local.get $i) (i32.add (local.get $i) (i32.const 3)))
    (local.set $sum (i32.add (local.get $sum) (array.get $arr_i32 (local.get $arr) (local.get $i))))
    (local.set $i (i32.add (local.get $i) (i32.const 1)))
    (br $lp)
   )
  )
  (local.get $sum)
 )

 ;; 7. Repeated calls to $temp-alloc-scalar are CSE'd across intervening global
 ;;    and linear-memory writes by --local-cse thanks to @binaryen.idempotent!
 ;; CSE:      (func $cse-across-effects
 ;; CSE:       (call $temp-alloc-scalar
 ;; CSE:       (global.set $g_mut
 ;; CSE:       (i32.store
 ;; CSE-NOT:   call $temp-alloc-scalar
 (func $cse-across-effects (export "cse_across_effects") (param $n i32) (result i32)
  (local $a i32)
  (local.set $a (call $temp-alloc-scalar (local.get $n)))
  (global.set $g_mut (i32.const 1))
  (i32.store (i32.const 0) (i32.const 2))
  (i32.add (local.get $a) (call $temp-alloc-scalar (local.get $n)))
 )

 ;; 8. Returning a pre-existing GC ref from an immutable field or immutable
 ;;    global is non-generative: BOTH removableIfUnused and idempotent!
 ;; CHECK:      (@binaryen.removable.if.unused)
 ;; CHECK-NEXT: (@binaryen.idempotent)
 ;; CHECK-NEXT: (func $imm-ref-getter
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (@binaryen.idempotent)
 ;; TNH-NEXT:   (func $imm-ref-getter
 (func $imm-ref-getter (export "imm_ref_getter") (param $b (ref $imm_box)) (param $c i32) (result (ref $imm_pair))
  (if (result (ref $imm_pair)) (local.get $c)
   (then (struct.get $imm_box $inner (local.get $b)))
   (else (global.get $g_imm))
  )
 )

 ;; 9. Returning a freshly allocated struct loaded out of a fresh immutable
 ;;    wrapper is STILL generative: removableIfUnused YES, idempotent NO!
 ;; CHECK:      (@binaryen.removable.if.unused)
 ;; CHECK-NEXT: (func $fresh-via-imm-wrapper
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (func $fresh-via-imm-wrapper
 (func $fresh-via-imm-wrapper (export "fresh_via_imm_wrapper") (param $x i32) (result (ref $imm_pair))
  (local $b (ref $imm_box))
  (local.set $b (struct.new $imm_box (struct.new $imm_pair (local.get $x) (i32.const 0))))
  (struct.get $imm_box $inner (local.get $b))
 )

 ;; 10. Reading a mutable struct field: removableIfUnused YES, idempotent NO!
 ;; CHECK:      (@binaryen.removable.if.unused)
 ;; CHECK-NEXT: (func $reads-mut-field
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (func $reads-mut-field
 (func $reads-mut-field (export "reads_mut_field") (param $p (ref $pair)) (result i32)
  (struct.get $pair $a (local.get $p))
 )

 ;; 11. Reading a mutable global: removableIfUnused YES, idempotent NO!
 ;; CHECK:      (@binaryen.removable.if.unused)
 ;; CHECK-NEXT: (func $reads-mut-global
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (func $reads-mut-global
 (func $reads-mut-global (export "reads_mut_global") (result i32)
  (global.get $g_mut)
 )

 ;; 12. Reading linear memory: removableIfUnused YES under -tnh, idempotent NO!
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $reads-mem
 ;; TNH:        (@binaryen.removable.if.unused)
 ;; TNH-NEXT:   (func $reads-mem
 (func $reads-mem (export "reads_mem") (param $p i32) (result i32)
  (i32.load (local.get $p))
 )

 ;; 13. Mutating a caller-passed struct: NEITHER removableIfUnused NOR idempotent.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $mutates-param
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $mutates-param
 (func $mutates-param (export "mutates_param") (param $p (ref $pair)) (result i32)
  (struct.set $pair $a (local.get $p) (i32.const 42))
  (i32.const 1)
 )

 ;; 14. Mutating a nested ref loaded out of a fresh wrapper struct: NEITHER.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $mutates-param-via-fresh
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $mutates-param-via-fresh
 (func $mutates-param-via-fresh (export "mutates_param_via_fresh") (param $p (ref $pair)) (result (ref $box))
  (local $b (ref $box))
  (local.set $b (struct.new $box (local.get $p)))
  (struct.set $pair $a (ref.as_non_null (struct.get $box $inner (local.get $b))) (i32.const 9))
  (local.get $b)
 )

 ;; 15. Writing a mutable global: NEITHER.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $writes-global
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $writes-global
 (func $writes-global (export "writes_global") (param $x i32) (result i32)
  (global.set $g_mut (local.get $x))
  (local.get $x)
 )

 ;; 16. Writing linear memory: NEITHER.
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $writes-mem
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $writes-mem
 (func $writes-mem (export "writes_mem") (param $p i32) (param $v i32) (result i32)
  (i32.store (local.get $p) (local.get $v))
  (local.get $v)
 )

 ;; 17. Throwing an exception: NEITHER even under -tnh!
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $may-throw
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $may-throw
 (func $may-throw (export "may_throw") (param $c i32) (result i32)
  (if (local.get $c)
   (then (throw $exn (i32.const 1)))
  )
  (i32.const 0)
 )

 ;; 18. Potentially infinite loop: NEITHER even under -tnh!
 ;; CHECK-NOT:  @binaryen.removable.if.unused
 ;; CHECK-NOT:  @binaryen.idempotent
 ;; CHECK:      (func $may-hang
 ;; TNH-NOT:    @binaryen.removable.if.unused
 ;; TNH-NOT:    @binaryen.idempotent
 ;; TNH:        (func $may-hang
 (func $may-hang (export "may_hang") (param $x i32) (result i32)
  (loop $lp
   (br_if $lp (i32.ne (local.get $x) (i32.const 0)))
  )
  (i32.const 0)
 )
)
