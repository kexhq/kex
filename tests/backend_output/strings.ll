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
  %v9 = load i64, ptr @constant(Anna)
  %v10 = load i64, ptr @constant(B\C3\A9la)
  %v11 = load i64, ptr @constant(Cili)
  %v12 = load i64, ptr @constant([])
  %v13 = call i64 @kex_cons(i64 %v11, i64 %v12)
  %v14 = call i64 @kex_cons(i64 %v10, i64 %v13)
  %v15 = call i64 @kex_cons(i64 %v9, i64 %v14)
  %v16 = load i64, ptr @constant(strings.kex:12:45)
  %v17 = call i64 @kex_value_enter(i64 %v16)
  %v18 = call tailcc i64 @"kex_strings:map/List__block1/1"(i64 %v15)
  %v19 = call i64 @kex_value_leave(i64 %v17, i64 %v18)
  %v20 = ptrtoint ptr @block.0 to i64
  %v21 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v21, i64 0, i64 %v20)
  call void @kex_set_part(i64 %v21, i64 1, i64 1)
  %v22 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v22, i64 0, i64 %v21)
  %v23 = load i64, ptr @constant(strings.kex:12:15)
  %v24 = call i64 @kex_value_enter(i64 %v23)
  %v25 = load i64, ptr @constant(#{})
  %v26 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v19, i64 %v22, i64 %v25)
  %v27 = call i64 @kex_value_leave(i64 %v24, i64 %v26)
  %v28 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v27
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
  %v17 = musttail call tailcc i64 @"kex_strings:each/List__block0/1"(i64 %v7)
  ret i64 %v17
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.1(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_strings:map/List__block1 into/2"(i64 %p0, i64 %p1) {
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
  %v9 = load i64, ptr @constant(Anna)
  %v10 = call i64 @kex_equal(i64 %v7, i64 %v9)
  %v11 = load i64, ptr @constant(true)
  %v12 = icmp eq i64 %v10, %v11
  br i1 %v12, label %l4, label %l5
l4:
  %v13 = load i64, ptr @constant(true)
  br label %l6
l5:
  %v14 = load i64, ptr @constant(B\C3\A9la)
  %v15 = call i64 @kex_equal(i64 %v7, i64 %v14)
  %v16 = load i64, ptr @constant(true)
  %v17 = icmp eq i64 %v15, %v16
  br i1 %v17, label %l7, label %l8
l7:
  %v18 = load i64, ptr @constant(true)
  br label %l6
l8:
  %v19 = load i64, ptr @constant(false)
  br label %l6
l6:
  %v20 = phi i64 [ %v13, %l4 ], [ %v18, %l7 ], [ %v19, %l8 ]
  %v21 = load i64, ptr @constant([])
  %v22 = call i64 @kex_cons(i64 %v20, i64 %v21)
  %v23 = call i64 @kex_list_fillRest(i64 %p1, i64 %v22)
  %v24 = musttail call tailcc i64 @"kex_strings:map/List__block1 into/2"(i64 %v8, i64 %v22)
  ret i64 %v24
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_strings:greeting/2"(i64 %p0, i64 %p1) {
entry:
  %v0 = load i64, ptr @constant(strings.kex:2:54)
  %v1 = call i64 @kex_value_enter(i64 %v0)
  %v2 = call i64 @kex_kex_show(i64 %p1)
  %v3 = call i64 @kex_value_leave(i64 %v1, i64 %v2)
  %v4 = load i64, ptr @constant(Szia, )
  %v5 = load i64, ptr @constant(! ()
  %v6 = load i64, ptr @constant() \C5\91)
  %v7 = call i64 @kex_tuple(i64 5)
  call void @kex_set_part(i64 %v7, i64 0, i64 %v4)
  call void @kex_set_part(i64 %v7, i64 1, i64 %p0)
  call void @kex_set_part(i64 %v7, i64 2, i64 %v5)
  call void @kex_set_part(i64 %v7, i64 3, i64 %v3)
  call void @kex_set_part(i64 %v7, i64 4, i64 %v6)
  %v8 = call i64 @kex_join(i64 %v7)
  ret i64 %v8
}

define internal tailcc i64 @"kex_strings:map/List__block1/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_strings:map/List__block1 into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

