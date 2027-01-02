define internal tailcc i64 @"kex_failures:main/0"() {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = call i64 @kex_cons(i64 13, i64 %v0)
  %v2 = call i64 @kex_cons(i64 9, i64 %v1)
  %v3 = load i64, ptr @constant(failures.kex:17:26)
  %v4 = call i64 @kex_value_enter(i64 %v3)
  %v5 = call tailcc i64 @"kex_failures:map/List__block0/1"(i64 %v2)
  %v6 = call i64 @kex_value_leave(i64 %v4, i64 %v5)
  %v7 = ptrtoint ptr @block.0 to i64
  %v8 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v8, i64 0, i64 %v7)
  call void @kex_set_part(i64 %v8, i64 1, i64 1)
  %v9 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v9, i64 0, i64 %v8)
  %v10 = load i64, ptr @constant(failures.kex:17:15)
  %v11 = call i64 @kex_value_enter(i64 %v10)
  %v12 = load i64, ptr @constant(#{})
  %v13 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v6, i64 %v9, i64 %v12)
  %v14 = call i64 @kex_value_leave(i64 %v11, i64 %v13)
  %v15 = load i64, ptr @constant([])
  %v16 = call i64 @kex_cons(i64 13, i64 %v15)
  %v17 = call i64 @kex_cons(i64 9, i64 %v16)
  %v18 = load i64, ptr @constant(failures.kex:18:26)
  %v19 = call i64 @kex_value_enter(i64 %v18)
  %v20 = call tailcc i64 @"kex_failures:map/List__block1/1"(i64 %v17)
  %v21 = call i64 @kex_value_leave(i64 %v19, i64 %v20)
  %v22 = ptrtoint ptr @block.1 to i64
  %v23 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v23, i64 0, i64 %v22)
  call void @kex_set_part(i64 %v23, i64 1, i64 1)
  %v24 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v24, i64 0, i64 %v23)
  %v25 = load i64, ptr @constant(failures.kex:18:15)
  %v26 = call i64 @kex_value_enter(i64 %v25)
  %v27 = load i64, ptr @constant(#{})
  %v28 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v21, i64 %v24, i64 %v27)
  %v29 = call i64 @kex_value_leave(i64 %v26, i64 %v28)
  %v30 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v29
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

define internal tailcc i64 @"kex_failures:map/List__block0 into/2"(i64 %p0, i64 %p1) {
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
  %v9 = call tailcc i64 @"kex_failures:quarter/1"(i64 %v7)
  %v10 = load i64, ptr @constant([])
  %v11 = call i64 @kex_cons(i64 %v9, i64 %v10)
  %v12 = call i64 @kex_list_fillRest(i64 %p1, i64 %v11)
  %v13 = musttail call tailcc i64 @"kex_failures:map/List__block0 into/2"(i64 %v8, i64 %v11)
  ret i64 %v13
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_failures:map/List__block1 into/2"(i64 %p0, i64 %p1) {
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
  %v9 = call tailcc i64 @"kex_failures:orZero/1"(i64 %v7)
  %v10 = load i64, ptr @constant([])
  %v11 = call i64 @kex_cons(i64 %v9, i64 %v10)
  %v12 = call i64 @kex_list_fillRest(i64 %p1, i64 %v11)
  %v13 = musttail call tailcc i64 @"kex_failures:map/List__block1 into/2"(i64 %v8, i64 %v11)
  ret i64 %v13
l3:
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
l1:
  %v11 = load i64, ptr @constant(Ok)
  %v12 = call i64 @kex_is_tagged(i64 %v0, i64 %v11, i64 1)
  %v13 = load i64, ptr @constant(true)
  %v14 = icmp eq i64 %v12, %v13
  br i1 %v14, label %l4, label %l5
l4:
  %v15 = call i64 @kex_part(i64 %v0, i64 1)
  %v16 = musttail call tailcc i64 @"kex_failures:half/1"(i64 %v15)
  ret i64 %v16
l5:
  %v17 = load i64, ptr @constant(failures.kex:5:26: )
  %v18 = call i64 @kex_fun_patternMismatch(i64 %v17, i64 %v0)
  ret i64 %v18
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
l6:
  %v16 = phi i64 [ %v13, %l4 ], [ %v15, %l5 ]
  call void @kex_try_end(ptr %v0)
  ret i64 %v16
l1:
  %v17 = call i64 @kex_failure()
  ret i64 1
}

define internal tailcc i64 @"kex_failures:half/1"(i64 %p0) {
entry:
  %v0 = call i64 @kex_rem(i64 %p0, i64 5)
  %v1 = call i64 @kex_equal(i64 %v0, i64 1)
  %v2 = load i64, ptr @constant(true)
  %v3 = icmp eq i64 %v1, %v2
  br i1 %v3, label %l0, label %l1
l0:
  %v4 = call i64 @kex_div(i64 %p0, i64 5, ptr @bytes(c"failures.kex:2:71: "), i64 19)
  %v5 = load i64, ptr @constant(Ok)
  %v6 = call i64 @kex_tagged(i64 2)
  call void @kex_set_part(i64 %v6, i64 0, i64 %v5)
  call void @kex_set_part(i64 %v6, i64 1, i64 %v4)
  ret i64 %v6
l1:
  %v7 = load i64, ptr @constant(false)
  %v8 = icmp eq i64 %v1, %v7
  br i1 %v8, label %l2, label %l3
l2:
  %v9 = load i64, ptr @constant(odd)
  %v10 = load i64, ptr @constant(Error)
  %v11 = call i64 @kex_tagged(i64 2)
  call void @kex_set_part(i64 %v11, i64 0, i64 %v10)
  call void @kex_set_part(i64 %v11, i64 1, i64 %v9)
  ret i64 %v11
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_failures:map/List__block0/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_failures:map/List__block0 into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

define internal tailcc i64 @"kex_failures:map/List__block1/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_failures:map/List__block1 into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

