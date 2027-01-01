define internal tailcc i64 @"kex_types:main/0"() {
entry:
  %v0 = load i64, ptr @constant(Circle)
  %v1 = call i64 @kex_tagged(i64 2)
  call void @kex_set_part(i64 %v1, i64 0, i64 %v0)
  call void @kex_set_part(i64 %v1, i64 1, i64 5)
  %v2 = load i64, ptr @constant(Box)
  %v3 = call i64 @kex_tagged(i64 3)
  call void @kex_set_part(i64 %v3, i64 0, i64 %v2)
  call void @kex_set_part(i64 %v3, i64 1, i64 5)
  call void @kex_set_part(i64 %v3, i64 2, i64 7)
  %v4 = load i64, ptr @constant(Dot)
  %v5 = load i64, ptr @constant([])
  %v6 = call i64 @kex_cons(i64 %v3, i64 %v5)
  %v7 = call i64 @kex_cons(i64 %v1, i64 %v6)
  %v8 = call i64 @kex_cons(i64 %v4, i64 %v7)
  %v9 = load i64, ptr @constant(types.kex:22:47)
  %v10 = call i64 @kex_value_enter(i64 %v9)
  %v11 = call tailcc i64 @"kex_types:map/List__block0/1"(i64 %v8)
  %v12 = call i64 @kex_value_leave(i64 %v10, i64 %v11)
  br label %l0
l0:
  %v13 = phi i64 [ %v12, %entry ]
  %v14 = ptrtoint ptr @block.0 to i64
  %v15 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v15, i64 0, i64 %v14)
  call void @kex_set_part(i64 %v15, i64 1, i64 1)
  %v16 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v16, i64 0, i64 %v15)
  %v17 = load i64, ptr @constant(types.kex:22:15)
  %v18 = call i64 @kex_value_enter(i64 %v17)
  %v19 = load i64, ptr @constant(#{})
  %v20 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v13, i64 %v16, i64 %v19)
  %v21 = call i64 @kex_value_leave(i64 %v18, i64 %v20)
  br label %l1
l1:
  %v22 = phi i64 [ %v21, %l0 ]
  %v23 = load i64, ptr @constant(Point)
  %v24 = call i64 @kex_tagged(i64 3)
  call void @kex_set_part(i64 %v24, i64 0, i64 %v23)
  call void @kex_set_part(i64 %v24, i64 1, i64 3)
  call void @kex_set_part(i64 %v24, i64 2, i64 1)
  %v25 = load i64, ptr @constant([])
  %v26 = call i64 @kex_cons(i64 %v24, i64 %v25)
  %v27 = load i64, ptr @constant(types.kex:23:36)
  %v28 = call i64 @kex_value_enter(i64 %v27)
  %v29 = call tailcc i64 @"kex_types:map/List__block1/1"(i64 %v26)
  %v30 = call i64 @kex_value_leave(i64 %v28, i64 %v29)
  br label %l2
l2:
  %v31 = phi i64 [ %v30, %l1 ]
  %v32 = load i64, ptr @constant(types.kex:23:48)
  %v33 = call i64 @kex_value_enter(i64 %v32)
  %v34 = call tailcc i64 @"kex_types:map/List__block2/1"(i64 %v31)
  %v35 = call i64 @kex_value_leave(i64 %v33, i64 %v34)
  br label %l3
l3:
  %v36 = phi i64 [ %v35, %l2 ]
  %v37 = ptrtoint ptr @block.1 to i64
  %v38 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v38, i64 0, i64 %v37)
  call void @kex_set_part(i64 %v38, i64 1, i64 1)
  %v39 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v39, i64 0, i64 %v38)
  %v40 = load i64, ptr @constant(types.kex:23:15)
  %v41 = call i64 @kex_value_enter(i64 %v40)
  %v42 = load i64, ptr @constant(#{})
  %v43 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v36, i64 %v39, i64 %v42)
  %v44 = call i64 @kex_value_leave(i64 %v41, i64 %v43)
  br label %l4
l4:
  %v45 = phi i64 [ %v44, %l3 ]
  %v46 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v45
l5:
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

define internal tailcc i64 @"kex_types:map/List__block0/1"(i64 %p0) {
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
  %v8 = call tailcc i64 @"kex_types:area/1"(i64 %v6)
  %v9 = call tailcc i64 @"kex_types:map/List__block0/1"(i64 %v7)
  %v10 = call i64 @kex_cons(i64 %v8, i64 %v9)
  ret i64 %v10
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_types:map/List__block1/1"(i64 %p0) {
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
  %v8 = call i64 @kex_part(i64 %v6, i64 1)
  %v9 = call i64 @kex_add(i64 %v8, i64 3, ptr null, i64 0)
  %v10 = call i64 @kex_part(i64 %v6, i64 2)
  %v11 = load i64, ptr @constant(Point)
  %v12 = call i64 @kex_tagged(i64 3)
  call void @kex_set_part(i64 %v12, i64 0, i64 %v11)
  call void @kex_set_part(i64 %v12, i64 1, i64 %v9)
  call void @kex_set_part(i64 %v12, i64 2, i64 %v10)
  %v13 = call tailcc i64 @"kex_types:map/List__block1/1"(i64 %v7)
  %v14 = call i64 @kex_cons(i64 %v12, i64 %v13)
  ret i64 %v14
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_types:map/List__block2/1"(i64 %p0) {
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
  %v8 = call i64 @kex_part(i64 %v6, i64 1)
  %v9 = call i64 @kex_part(i64 %v6, i64 2)
  %v10 = call i64 @kex_add(i64 %v8, i64 %v9, ptr null, i64 0)
  %v11 = call tailcc i64 @"kex_types:map/List__block2/1"(i64 %v7)
  %v12 = call i64 @kex_cons(i64 %v10, i64 %v11)
  ret i64 %v12
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_types:area/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(Dot)
  %v1 = icmp eq i64 %p0, %v0
  br i1 %v1, label %l0, label %l1
l0:
  ret i64 1
l1:
  %v2 = load i64, ptr @constant(Circle)
  %v3 = call i64 @kex_is_tagged(i64 %p0, i64 %v2, i64 1)
  %v4 = load i64, ptr @constant(true)
  %v5 = icmp eq i64 %v3, %v4
  br i1 %v5, label %l2, label %l3
l2:
  %v6 = call i64 @kex_part(i64 %p0, i64 1)
  %v7 = call i64 @kex_mul(i64 7, i64 %v6, ptr null, i64 0)
  %v8 = call i64 @kex_mul(i64 %v7, i64 %v6, ptr null, i64 0)
  ret i64 %v8
l3:
  %v9 = load i64, ptr @constant(Box)
  %v10 = call i64 @kex_is_tagged(i64 %p0, i64 %v9, i64 2)
  %v11 = load i64, ptr @constant(true)
  %v12 = icmp eq i64 %v10, %v11
  br i1 %v12, label %l4, label %l5
l4:
  %v13 = call i64 @kex_part(i64 %p0, i64 1)
  %v14 = call i64 @kex_part(i64 %p0, i64 2)
  %v15 = call i64 @kex_mul(i64 %v13, i64 %v14, ptr null, i64 0)
  ret i64 %v15
l5:
  call void @kex_no_clause()
  unreachable
l6:
  call void @kex_no_clause()
  unreachable
}

