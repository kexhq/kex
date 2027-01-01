define internal tailcc i64 @"kex_failures:main/0"() {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = call i64 @kex_cons(i64 13, i64 %v0)
  %v2 = call i64 @kex_cons(i64 9, i64 %v1)
  %v3 = load i64, ptr @constant(failures.kex:17:26)
  %v4 = call i64 @kex_value_enter(i64 %v3)
  %v5 = call tailcc i64 @"kex_failures:map/List__block0/1"(i64 %v2)
  %v6 = call i64 @kex_value_leave(i64 %v4, i64 %v5)
  br label %l0
l0:
  %v7 = phi i64 [ %v6, %entry ]
  %v8 = ptrtoint ptr @block.0 to i64
  %v9 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v9, i64 0, i64 %v8)
  call void @kex_set_part(i64 %v9, i64 1, i64 1)
  %v10 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v10, i64 0, i64 %v9)
  %v11 = load i64, ptr @constant(failures.kex:17:15)
  %v12 = call i64 @kex_value_enter(i64 %v11)
  %v13 = load i64, ptr @constant(#{})
  %v14 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v7, i64 %v10, i64 %v13)
  %v15 = call i64 @kex_value_leave(i64 %v12, i64 %v14)
  br label %l1
l1:
  %v16 = phi i64 [ %v15, %l0 ]
  %v17 = load i64, ptr @constant([])
  %v18 = call i64 @kex_cons(i64 13, i64 %v17)
  %v19 = call i64 @kex_cons(i64 9, i64 %v18)
  %v20 = load i64, ptr @constant(failures.kex:18:26)
  %v21 = call i64 @kex_value_enter(i64 %v20)
  %v22 = call tailcc i64 @"kex_failures:map/List__block1/1"(i64 %v19)
  %v23 = call i64 @kex_value_leave(i64 %v21, i64 %v22)
  br label %l2
l2:
  %v24 = phi i64 [ %v23, %l1 ]
  %v25 = ptrtoint ptr @block.1 to i64
  %v26 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v26, i64 0, i64 %v25)
  call void @kex_set_part(i64 %v26, i64 1, i64 1)
  %v27 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v27, i64 0, i64 %v26)
  %v28 = load i64, ptr @constant(failures.kex:18:15)
  %v29 = call i64 @kex_value_enter(i64 %v28)
  %v30 = load i64, ptr @constant(#{})
  %v31 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v24, i64 %v27, i64 %v30)
  %v32 = call i64 @kex_value_leave(i64 %v29, i64 %v31)
  br label %l3
l3:
  %v33 = phi i64 [ %v32, %l2 ]
  %v34 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v33
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.0(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @block.1(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_failures:map/List__block0/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = icmp eq i64 %p0, %v0
  br i1 %v1, label %l0, label %l1
l0:
  %v2 = load i64, ptr @constant([])
  ret i64 %v2
l1:
  %v3 = call i64 @kex_is_cons(i64 %p0)
  %v4 = load i64, ptr @constant(true)
  %v5 = icmp eq i64 %v3, %v4
  br i1 %v5, label %l2, label %l3
l2:
  %v6 = call i64 @kex_part(i64 %p0, i64 0)
  %v7 = call i64 @kex_part(i64 %p0, i64 1)
  %v8 = call tailcc i64 @"kex_failures:quarter/1"(i64 %v6)
  %v9 = call tailcc i64 @"kex_failures:map/List__block0/1"(i64 %v7)
  %v10 = call i64 @kex_cons(i64 %v8, i64 %v9)
  ret i64 %v10
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_failures:map/List__block1/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = icmp eq i64 %p0, %v0
  br i1 %v1, label %l0, label %l1
l0:
  %v2 = load i64, ptr @constant([])
  ret i64 %v2
l1:
  %v3 = call i64 @kex_is_cons(i64 %p0)
  %v4 = load i64, ptr @constant(true)
  %v5 = icmp eq i64 %v3, %v4
  br i1 %v5, label %l2, label %l3
l2:
  %v6 = call i64 @kex_part(i64 %p0, i64 0)
  %v7 = call i64 @kex_part(i64 %p0, i64 1)
  %v8 = call tailcc i64 @"kex_failures:orZero/1"(i64 %v6)
  %v9 = call tailcc i64 @"kex_failures:map/List__block1/1"(i64 %v7)
  %v10 = call i64 @kex_cons(i64 %v8, i64 %v9)
  ret i64 %v10
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_failures:quarter/1"(i64 %p0) {
entry:
  %v0 = call tailcc i64 @"kex_failures:half/1"(i64 %p0)
  %v1 = load i64, ptr @constant(Error)
  %v2 = call i64 @kex_is_tagged(i64 %v0, i64 %v1, i64 1)
  %v3 = load i64, ptr @constant(true)
  %v4 = icmp eq i64 %v2, %v3
  br i1 %v4, label %l0, label %l1
l0:
  %v5 = call i64 @kex_part(i64 %v0, i64 1)
  %v6 = load i64, ptr @constant(None)
  %v7 = icmp eq i64 %v5, %v6
  br i1 %v7, label %l2, label %l3
l2:
  %v8 = load i64, ptr @constant(None)
  ret i64 %v8
l3:
  %v9 = load i64, ptr @constant(Error)
  %v10 = call i64 @kex_tagged(i64 2)
  call void @kex_set_part(i64 %v10, i64 0, i64 %v9)
  call void @kex_set_part(i64 %v10, i64 1, i64 %v5)
  ret i64 %v10
l4:
  call void @kex_no_clause()
  unreachable
l1:
  %v11 = load i64, ptr @constant(Ok)
  %v12 = call i64 @kex_is_tagged(i64 %v0, i64 %v11, i64 1)
  %v13 = load i64, ptr @constant(true)
  %v14 = icmp eq i64 %v12, %v13
  br i1 %v14, label %l5, label %l6
l5:
  %v15 = call i64 @kex_part(i64 %v0, i64 1)
  %v16 = musttail call tailcc i64 @"kex_failures:half/1"(i64 %v15)
  ret i64 %v16
l6:
  %v17 = load i64, ptr @constant(failures.kex:5:26: )
  %v18 = call i64 @kex_fun_patternMismatch(i64 %v17, i64 %v0)
  ret i64 %v18
l7:
  call void @kex_no_clause()
  unreachable
l8:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_failures:orZero/1"(i64 %p0) {
entry:
  %v0 = alloca [512 x i8], align 16
  call void @kex_try_begin(ptr %v0, i64 0)
  %v1 = call i32 @_setjmp(ptr %v0) returns_twice
  %v2 = icmp eq i32 %v1, 0
  br i1 %v2, label %l0, label %l1
l0:
  %v3 = call tailcc i64 @"kex_failures:quarter/1"(i64 %p0)
  %v4 = load i64, ptr @constant(Error)
  %v5 = call i64 @kex_is_tagged(i64 %v3, i64 %v4, i64 1)
  %v6 = load i64, ptr @constant(true)
  %v7 = icmp eq i64 %v5, %v6
  br i1 %v7, label %l2, label %l3
l2:
  %v8 = call i64 @kex_part(i64 %v3, i64 1)
  call void @kex_try_failed(i64 %v8)
  unreachable
l3:
  %v9 = load i64, ptr @constant(Ok)
  %v10 = call i64 @kex_is_tagged(i64 %v3, i64 %v9, i64 1)
  %v11 = load i64, ptr @constant(true)
  %v12 = icmp eq i64 %v10, %v11
  br i1 %v12, label %l4, label %l5
l4:
  %v13 = call i64 @kex_part(i64 %v3, i64 1)
  br label %l6
l5:
  %v14 = load i64, ptr @constant(failures.kex:10:30: )
  %v15 = call i64 @kex_fun_patternMismatch(i64 %v14, i64 %v3)
  br label %l6
l7:
  call void @kex_no_clause()
  unreachable
l6:
  %v16 = phi i64 [ %v13, %l4 ], [ %v15, %l5 ]
  call void @kex_try_end(ptr %v0)
  ret i64 %v16
l1:
  %v17 = call i64 @kex_failure()
  ret i64 1
l8:
  call void @kex_try_failed(i64 %v17)
  unreachable
l9:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_failures:half/1"(i64 %p0) {
entry:
  %v0 = call i64 @kex_rem(i64 %p0, i64 5)
  %v1 = call i64 @kex_equal(i64 %v0, i64 1)
  br label %l0
l0:
  %v2 = phi i64 [ %v1, %entry ]
  %v3 = load i64, ptr @constant(true)
  %v4 = call i64 @kex_equal(i64 %v2, i64 %v3)
  %v5 = load i64, ptr @constant(true)
  %v6 = icmp eq i64 %v4, %v5
  br i1 %v6, label %l1, label %l2
l1:
  %v7 = call i64 @kex_div(i64 %p0, i64 5, ptr @bytes(c"failures.kex:2:71: "), i64 19)
  %v8 = load i64, ptr @constant(Ok)
  %v9 = call i64 @kex_tagged(i64 2)
  call void @kex_set_part(i64 %v9, i64 0, i64 %v8)
  call void @kex_set_part(i64 %v9, i64 1, i64 %v7)
  ret i64 %v9
l2:
  %v10 = load i64, ptr @constant(false)
  %v11 = call i64 @kex_equal(i64 %v2, i64 %v10)
  %v12 = load i64, ptr @constant(true)
  %v13 = icmp eq i64 %v11, %v12
  br i1 %v13, label %l3, label %l4
l3:
  %v14 = load i64, ptr @constant(odd)
  %v15 = load i64, ptr @constant(Error)
  %v16 = call i64 @kex_tagged(i64 2)
  call void @kex_set_part(i64 %v16, i64 0, i64 %v15)
  call void @kex_set_part(i64 %v16, i64 1, i64 %v14)
  ret i64 %v16
l4:
  call void @kex_no_clause()
  unreachable
l5:
  call void @kex_no_clause()
  unreachable
}

