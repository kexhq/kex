define internal tailcc i64 @"kex_numbers:main/0"() {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = call i64 @kex_cons(i64 9, i64 %v0)
  %v2 = call i64 @kex_cons(i64 7, i64 %v1)
  %v3 = load i64, ptr @constant(numbers.kex:18:15)
  %v4 = call i64 @kex_value_enter(i64 %v3)
  %v5 = call tailcc i64 @"kex_numbers:each/List__block0/1"(i64 %v2)
  %v6 = call i64 @kex_value_leave(i64 %v4, i64 %v5)
  %v7 = call i64 @kex_float(double 0x3FF0000000000000)
  %v8 = call i64 @kex_float(double 0x4000000000000000)
  %v9 = load i64, ptr @constant([])
  %v10 = call i64 @kex_cons(i64 %v8, i64 %v9)
  %v11 = call i64 @kex_cons(i64 %v7, i64 %v10)
  %v12 = load i64, ptr @constant(numbers.kex:19:19)
  %v13 = call i64 @kex_value_enter(i64 %v12)
  %v14 = call tailcc i64 @"kex_numbers:each/List__block1/1"(i64 %v11)
  %v15 = call i64 @kex_value_leave(i64 %v13, i64 %v14)
  %v16 = load i64, ptr @constant([])
  %v17 = call i64 @kex_cons(i64 23, i64 %v16)
  %v18 = call i64 @kex_cons(i64 11, i64 %v17)
  %v19 = load i64, ptr @constant(numbers.kex:20:16)
  %v20 = call i64 @kex_value_enter(i64 %v19)
  %v21 = call tailcc i64 @"kex_numbers:each/List__block2/1"(i64 %v18)
  %v22 = call i64 @kex_value_leave(i64 %v20, i64 %v21)
  %v23 = load i64, ptr @constant([])
  %v24 = call i64 @kex_cons(i64 7, i64 %v23)
  %v25 = call i64 @kex_cons(i64 1, i64 %v24)
  %v26 = call i64 @kex_cons(i64 -5, i64 %v25)
  %v27 = load i64, ptr @constant(numbers.kex:21:30)
  %v28 = call i64 @kex_value_enter(i64 %v27)
  %v29 = call tailcc i64 @"kex_numbers:map/List__block3/1"(i64 %v26)
  %v30 = call i64 @kex_value_leave(i64 %v28, i64 %v29)
  %v31 = ptrtoint ptr @block.0 to i64
  %v32 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v32, i64 0, i64 %v31)
  call void @kex_set_part(i64 %v32, i64 1, i64 1)
  %v33 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v33, i64 0, i64 %v32)
  %v34 = load i64, ptr @constant(numbers.kex:21:15)
  %v35 = call i64 @kex_value_enter(i64 %v34)
  %v36 = load i64, ptr @constant(#{})
  %v37 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v30, i64 %v33, i64 %v36)
  %v38 = call i64 @kex_value_leave(i64 %v35, i64 %v37)
  %v39 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v38
}

define internal tailcc i64 @block.0(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_numbers:each/List__block0/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = icmp eq i64 %p0, %v0
  br i1 %v1, label %l0, label %l1
l0:
  %v2 = load i64, ptr @constant(Kex.Unit)
  ret i64 %v2
l1:
  %v3 = call i64 @kex_is_cons(i64 %p0)
  %v4 = load i64, ptr @constant(true)
  %v5 = icmp eq i64 %v3, %v4
  br i1 %v5, label %l2, label %l3
l2:
  %v6 = call i64 @kex_part(i64 %p0, i64 0)
  %v7 = call i64 @kex_part(i64 %p0, i64 1)
  %v8 = call i64 @kex_add(i64 %v6, i64 3, ptr null, i64 0)
  %v9 = call i64 @kex_mul(i64 %v6, i64 %v8, ptr null, i64 0)
  %v10 = ptrtoint ptr @block.1 to i64
  %v11 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v11, i64 0, i64 %v10)
  call void @kex_set_part(i64 %v11, i64 1, i64 1)
  %v12 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v12, i64 0, i64 %v11)
  %v13 = load i64, ptr @constant(numbers.kex:18:33)
  %v14 = call i64 @kex_value_enter(i64 %v13)
  %v15 = load i64, ptr @constant(#{})
  %v16 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v9, i64 %v12, i64 %v15)
  %v17 = call i64 @kex_value_leave(i64 %v14, i64 %v16)
  %v18 = musttail call tailcc i64 @"kex_numbers:each/List__block0/1"(i64 %v7)
  ret i64 %v18
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.1(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_numbers:each/List__block1/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = icmp eq i64 %p0, %v0
  br i1 %v1, label %l0, label %l1
l0:
  %v2 = load i64, ptr @constant(Kex.Unit)
  ret i64 %v2
l1:
  %v3 = call i64 @kex_is_cons(i64 %p0)
  %v4 = load i64, ptr @constant(true)
  %v5 = icmp eq i64 %v3, %v4
  br i1 %v5, label %l2, label %l3
l2:
  %v6 = call i64 @kex_part(i64 %p0, i64 0)
  %v7 = call i64 @kex_part(i64 %p0, i64 1)
  %v8 = call double @kex_float_value(i64 %v6)
  %v9 = call tailcc double @"kex_numbers:halfway/2"(double %v8, double 0x4004000000000000)
  %v10 = ptrtoint ptr @block.2 to i64
  %v11 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v11, i64 0, i64 %v10)
  call void @kex_set_part(i64 %v11, i64 1, i64 1)
  %v12 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v12, i64 0, i64 %v11)
  %v13 = load i64, ptr @constant(numbers.kex:19:37)
  %v14 = call i64 @kex_value_enter(i64 %v13)
  %v15 = call i64 @kex_float(double %v9)
  %v16 = load i64, ptr @constant(#{})
  %v17 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v15, i64 %v12, i64 %v16)
  %v18 = call i64 @kex_value_leave(i64 %v14, i64 %v17)
  %v19 = musttail call tailcc i64 @"kex_numbers:each/List__block1/1"(i64 %v7)
  ret i64 %v19
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.2(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_numbers:each/List__block2/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = icmp eq i64 %p0, %v0
  br i1 %v1, label %l0, label %l1
l0:
  %v2 = load i64, ptr @constant(Kex.Unit)
  ret i64 %v2
l1:
  %v3 = call i64 @kex_is_cons(i64 %p0)
  %v4 = load i64, ptr @constant(true)
  %v5 = icmp eq i64 %v3, %v4
  br i1 %v5, label %l2, label %l3
l2:
  %v6 = call i64 @kex_part(i64 %p0, i64 0)
  %v7 = call i64 @kex_part(i64 %p0, i64 1)
  %v8 = call i64 @kex_at_least(i64 %v6, i64 3)
  %v9 = load i64, ptr @constant(true)
  %v10 = icmp eq i64 %v8, %v9
  br i1 %v10, label %l4, label %l5
l4:
  %v11 = call i64 @kex_less(i64 %v6, i64 21)
  br label %l6
l5:
  %v12 = load i64, ptr @constant(false)
  %v13 = icmp eq i64 %v8, %v12
  br i1 %v13, label %l7, label %l8
l7:
  %v14 = load i64, ptr @constant(false)
  br label %l6
l8:
  call void @kex_no_clause()
  unreachable
l6:
  %v15 = phi i64 [ %v11, %l4 ], [ %v14, %l7 ]
  %v16 = ptrtoint ptr @block.3 to i64
  %v17 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v17, i64 0, i64 %v16)
  call void @kex_set_part(i64 %v17, i64 1, i64 1)
  %v18 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v18, i64 0, i64 %v17)
  %v19 = load i64, ptr @constant(numbers.kex:20:34)
  %v20 = call i64 @kex_value_enter(i64 %v19)
  %v21 = load i64, ptr @constant(#{})
  %v22 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v15, i64 %v18, i64 %v21)
  %v23 = call i64 @kex_value_leave(i64 %v20, i64 %v22)
  %v24 = musttail call tailcc i64 @"kex_numbers:each/List__block2/1"(i64 %v7)
  ret i64 %v24
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.3(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_numbers:map/List__block3 into/2"(i64 %p0, i64 %p1) {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = icmp eq i64 %p0, %v0
  br i1 %v1, label %l0, label %l1
l0:
  %v2 = load i64, ptr @constant([])
  %v3 = call i64 @kex_list_fillRest(i64 %p1, i64 %v2)
  ret i64 %v3
l1:
  %v4 = call i64 @kex_is_cons(i64 %p0)
  %v5 = load i64, ptr @constant(true)
  %v6 = icmp eq i64 %v4, %v5
  br i1 %v6, label %l2, label %l3
l2:
  %v7 = call i64 @kex_part(i64 %p0, i64 0)
  %v8 = call i64 @kex_part(i64 %p0, i64 1)
  %v9 = call tailcc i64 @"kex_numbers:sign/1"(i64 %v7)
  %v10 = load i64, ptr @constant([])
  %v11 = call i64 @kex_cons(i64 %v9, i64 %v10)
  %v12 = call i64 @kex_list_fillRest(i64 %p1, i64 %v11)
  %v13 = musttail call tailcc i64 @"kex_numbers:map/List__block3 into/2"(i64 %v8, i64 %v11)
  ret i64 %v13
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc double @"kex_numbers:halfway/2"(double %p0, double %p1) {
entry:
  %v0 = fadd double %p0, %p1
  %v1 = call double @llvm.fabs.f64(double %v0)
  %v2 = fcmp one double %v1, 0x7FF0000000000000
  br i1 %v2, label %l0, label %l1
l1:
  call void @kex_float_failed(i64 0, double %p0, double %p1, ptr @bytes(c"numbers.kex:4:49: "), i64 18)
  unreachable
l0:
  %v3 = fdiv double %v0, 0x4000000000000000
  %v4 = call double @llvm.fabs.f64(double %v3)
  %v5 = fcmp one double %v4, 0x7FF0000000000000
  br i1 %v5, label %l2, label %l3
l3:
  call void @kex_float_failed(i64 3, double %v0, double 0x4000000000000000, ptr @bytes(c"numbers.kex:4:54: "), i64 18)
  unreachable
l2:
  ret double %v3
}

define internal tailcc i64 @"kex_numbers:sign/1"(i64 %p0) {
entry:
  %v0 = call i64 @kex_less(i64 %p0, i64 1)
  %v1 = load i64, ptr @constant(true)
  %v2 = icmp eq i64 %v0, %v1
  br i1 %v2, label %l0, label %l1
l0:
  ret i64 -1
l1:
  %v3 = load i64, ptr @constant(false)
  %v4 = icmp eq i64 %v0, %v3
  br i1 %v4, label %l2, label %l3
l2:
  %v5 = call i64 @kex_equal(i64 %p0, i64 1)
  %v6 = load i64, ptr @constant(true)
  %v7 = icmp eq i64 %v5, %v6
  br i1 %v7, label %l4, label %l5
l4:
  ret i64 1
l5:
  %v8 = load i64, ptr @constant(false)
  %v9 = icmp eq i64 %v5, %v8
  br i1 %v9, label %l6, label %l7
l6:
  %v10 = load i64, ptr @constant(Kex.Unit)
  br label %l8
l7:
  call void @kex_no_clause()
  unreachable
l3:
  call void @kex_no_clause()
  unreachable
l8:
  %v11 = phi i64 [ %v10, %l6 ]
  ret i64 3
}

define internal tailcc i64 @"kex_numbers:map/List__block3/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_numbers:map/List__block3 into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

