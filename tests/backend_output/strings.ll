define internal tailcc i64 @"kex_strings:main/0"() {
entry:
  %v0 = load i64, ptr @constant(Anna)
  %v1 = load i64, ptr @constant(B\C3\A9la)
  %v2 = load i64, ptr @constant([])
  %v3 = call i64 @kex_cons(i64 %v1, i64 %v2)
  %v4 = call i64 @kex_cons(i64 %v0, i64 %v3)
  %v5 = load i64, ptr @constant(strings.kex:11:26)
  %v6 = call i64 @kex_value_enter(i64 %v5)
  %v7 = call tailcc i64 @"kex_strings:each/List__block0/1"(i64 %v4)
  %v8 = call i64 @kex_value_leave(i64 %v6, i64 %v7)
  br label %l0
l0:
  %v9 = phi i64 [ %v8, %entry ]
  %v10 = load i64, ptr @constant(Anna)
  %v11 = load i64, ptr @constant(B\C3\A9la)
  %v12 = load i64, ptr @constant(Cili)
  %v13 = load i64, ptr @constant([])
  %v14 = call i64 @kex_cons(i64 %v12, i64 %v13)
  %v15 = call i64 @kex_cons(i64 %v11, i64 %v14)
  %v16 = call i64 @kex_cons(i64 %v10, i64 %v15)
  %v17 = load i64, ptr @constant(strings.kex:12:45)
  %v18 = call i64 @kex_value_enter(i64 %v17)
  %v19 = call tailcc i64 @"kex_strings:map/List__block1/1"(i64 %v16)
  %v20 = call i64 @kex_value_leave(i64 %v18, i64 %v19)
  br label %l1
l1:
  %v21 = phi i64 [ %v20, %l0 ]
  %v22 = ptrtoint ptr @block.0 to i64
  %v23 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v23, i64 0, i64 %v22)
  call void @kex_set_part(i64 %v23, i64 1, i64 1)
  %v24 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v24, i64 0, i64 %v23)
  %v25 = load i64, ptr @constant(strings.kex:12:15)
  %v26 = call i64 @kex_value_enter(i64 %v25)
  %v27 = load i64, ptr @constant(#{})
  %v28 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v21, i64 %v24, i64 %v27)
  %v29 = call i64 @kex_value_leave(i64 %v26, i64 %v28)
  br label %l2
l2:
  %v30 = phi i64 [ %v29, %l1 ]
  %v31 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v30
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.0(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_strings:each/List__block0/1"(i64 %p0) {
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
  %v8 = call tailcc i64 @"kex_strings:greeting/2"(i64 %v6, i64 15)
  %v9 = ptrtoint ptr @block.1 to i64
  %v10 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v10, i64 0, i64 %v9)
  call void @kex_set_part(i64 %v10, i64 1, i64 1)
  %v11 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v11, i64 0, i64 %v10)
  %v12 = load i64, ptr @constant(strings.kex:11:47)
  %v13 = call i64 @kex_value_enter(i64 %v12)
  %v14 = load i64, ptr @constant(#{})
  %v15 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v8, i64 %v11, i64 %v14)
  %v16 = call i64 @kex_value_leave(i64 %v13, i64 %v15)
  br label %l4
l4:
  %v17 = phi i64 [ %v16, %l2 ]
  %v18 = musttail call tailcc i64 @"kex_strings:each/List__block0/1"(i64 %v7)
  ret i64 %v18
l3:
  call void @kex_no_clause()
  unreachable
l5:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.1(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_strings:map/List__block1/1"(i64 %p0) {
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
  %v8 = load i64, ptr @constant(Anna)
  %v9 = call i64 @kex_equal(i64 %v6, i64 %v8)
  %v10 = load i64, ptr @constant(true)
  %v11 = icmp eq i64 %v9, %v10
  br i1 %v11, label %l4, label %l5
l4:
  %v12 = load i64, ptr @constant(true)
  br label %l6
l5:
  %v13 = load i64, ptr @constant(B\C3\A9la)
  %v14 = call i64 @kex_equal(i64 %v6, i64 %v13)
  %v15 = load i64, ptr @constant(true)
  %v16 = icmp eq i64 %v14, %v15
  br i1 %v16, label %l7, label %l8
l7:
  %v17 = load i64, ptr @constant(true)
  br label %l6
l8:
  %v18 = load i64, ptr @constant(false)
  br label %l6
l9:
  call void @kex_no_clause()
  unreachable
l6:
  %v19 = phi i64 [ %v12, %l4 ], [ %v17, %l7 ], [ %v18, %l8 ]
  %v20 = call tailcc i64 @"kex_strings:map/List__block1/1"(i64 %v7)
  %v21 = call i64 @kex_cons(i64 %v19, i64 %v20)
  ret i64 %v21
l3:
  call void @kex_no_clause()
  unreachable
l10:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_strings:greeting/2"(i64 %p0, i64 %p1) {
entry:
  %v0 = load i64, ptr @constant(strings.kex:2:54)
  %v1 = call i64 @kex_value_enter(i64 %v0)
  %v2 = call i64 @kex_kex_show(i64 %p1)
  %v3 = call i64 @kex_value_leave(i64 %v1, i64 %v2)
  br label %l0
l0:
  %v4 = phi i64 [ %v3, %entry ]
  %v5 = load i64, ptr @constant(Szia, )
  %v6 = load i64, ptr @constant(! ()
  %v7 = load i64, ptr @constant() \C5\91)
  %v8 = call i64 @kex_tuple(i64 5)
  call void @kex_set_part(i64 %v8, i64 0, i64 %v5)
  call void @kex_set_part(i64 %v8, i64 1, i64 %p0)
  call void @kex_set_part(i64 %v8, i64 2, i64 %v6)
  call void @kex_set_part(i64 %v8, i64 3, i64 %v4)
  call void @kex_set_part(i64 %v8, i64 4, i64 %v7)
  %v9 = call i64 @kex_join(i64 %v8)
  ret i64 %v9
l1:
  call void @kex_no_clause()
  unreachable
}

