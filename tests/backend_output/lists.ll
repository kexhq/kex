define internal tailcc i64 @"kex_lists:main/0"() {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = call i64 @kex_cons(i64 7, i64 %v0)
  %v2 = call i64 @kex_cons(i64 5, i64 %v1)
  %v3 = call i64 @kex_cons(i64 3, i64 %v2)
  %v4 = call tailcc i64 @"kex_lists:doubled/1"(i64 %v3)
  %v5 = call tailcc i64 @"kex_lists:total/2"(i64 %v4, i64 1)
  %v6 = ptrtoint ptr @block.0 to i64
  %v7 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v7, i64 0, i64 %v6)
  call void @kex_set_part(i64 %v7, i64 1, i64 1)
  %v8 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v8, i64 0, i64 %v7)
  %v9 = load i64, ptr @constant(lists.kex:19:15)
  %v10 = call i64 @kex_value_enter(i64 %v9)
  %v11 = load i64, ptr @constant(#{})
  %v12 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v5, i64 %v8, i64 %v11)
  %v13 = call i64 @kex_value_leave(i64 %v10, i64 %v12)
  br label %l0
l0:
  %v14 = phi i64 [ %v13, %entry ]
  %v15 = load i64, ptr @constant([])
  %v16 = call i64 @kex_cons(i64 5, i64 %v15)
  %v17 = call i64 @kex_cons(i64 3, i64 %v16)
  %v18 = load i64, ptr @constant([])
  %v19 = call i64 @kex_cons(i64 7, i64 %v18)
  %v20 = call i64 @kex_cons(i64 5, i64 %v19)
  %v21 = call i64 @kex_cons(i64 3, i64 %v20)
  %v22 = load i64, ptr @constant([])
  %v23 = call i64 @kex_cons(i64 %v21, i64 %v22)
  %v24 = call i64 @kex_cons(i64 %v17, i64 %v23)
  %v25 = load i64, ptr @constant(lists.kex:20:39)
  %v26 = call i64 @kex_value_enter(i64 %v25)
  %v27 = call tailcc i64 @"kex_lists:map/List__block0/1"(i64 %v24)
  %v28 = call i64 @kex_value_leave(i64 %v26, i64 %v27)
  br label %l1
l1:
  %v29 = phi i64 [ %v28, %l0 ]
  %v30 = ptrtoint ptr @block.1 to i64
  %v31 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v31, i64 0, i64 %v30)
  call void @kex_set_part(i64 %v31, i64 1, i64 1)
  %v32 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v32, i64 0, i64 %v31)
  %v33 = load i64, ptr @constant(lists.kex:20:15)
  %v34 = call i64 @kex_value_enter(i64 %v33)
  %v35 = load i64, ptr @constant(#{})
  %v36 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v29, i64 %v32, i64 %v35)
  %v37 = call i64 @kex_value_leave(i64 %v34, i64 %v36)
  br label %l2
l2:
  %v38 = phi i64 [ %v37, %l1 ]
  %v39 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v38
l3:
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

define internal tailcc i64 @"kex_lists:doubled/1"(i64 %p0) {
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
  %v8 = call i64 @kex_mul(i64 %v6, i64 5, ptr null, i64 0)
  %v9 = call tailcc i64 @"kex_lists:doubled/1"(i64 %v7)
  %v10 = call i64 @kex_cons(i64 %v8, i64 %v9)
  ret i64 %v10
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_lists:total/2"(i64 %p0, i64 %p1) {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = icmp eq i64 %p0, %v0
  br i1 %v1, label %l0, label %l1
l0:
  ret i64 %p1
l1:
  %v2 = call i64 @kex_is_cons(i64 %p0)
  %v3 = load i64, ptr @constant(true)
  %v4 = icmp eq i64 %v2, %v3
  br i1 %v4, label %l2, label %l3
l2:
  %v5 = call i64 @kex_part(i64 %p0, i64 0)
  %v6 = call i64 @kex_part(i64 %p0, i64 1)
  %v7 = call i64 @kex_add(i64 %p1, i64 %v5, ptr null, i64 0)
  %v8 = musttail call tailcc i64 @"kex_lists:total/2"(i64 %v6, i64 %v7)
  ret i64 %v8
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_lists:map/List__block0/1"(i64 %p0) {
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
  %v8 = call i64 @kex_is_cons(i64 %v6)
  %v9 = load i64, ptr @constant(true)
  %v10 = icmp eq i64 %v8, %v9
  br i1 %v10, label %l4, label %l5
l4:
  %v11 = call i64 @kex_part(i64 %v6, i64 0)
  %v12 = call i64 @kex_same_number(i64 %v11, i64 3)
  %v13 = load i64, ptr @constant(true)
  %v14 = icmp eq i64 %v12, %v13
  br i1 %v14, label %l6, label %l5
l6:
  %v15 = call i64 @kex_part(i64 %v6, i64 1)
  %v16 = call i64 @kex_is_cons(i64 %v15)
  %v17 = load i64, ptr @constant(true)
  %v18 = icmp eq i64 %v16, %v17
  br i1 %v18, label %l7, label %l5
l7:
  %v19 = call i64 @kex_part(i64 %v15, i64 0)
  %v20 = call i64 @kex_same_number(i64 %v19, i64 5)
  %v21 = load i64, ptr @constant(true)
  %v22 = icmp eq i64 %v20, %v21
  br i1 %v22, label %l8, label %l5
l8:
  %v23 = call i64 @kex_part(i64 %v15, i64 1)
  %v24 = load i64, ptr @constant([])
  %v25 = icmp eq i64 %v23, %v24
  br i1 %v25, label %l9, label %l5
l9:
  br label %l10
l5:
  %v26 = call i64 @kex_is_cons(i64 %v6)
  %v27 = load i64, ptr @constant(true)
  %v28 = icmp eq i64 %v26, %v27
  br i1 %v28, label %l11, label %l12
l11:
  %v29 = call i64 @kex_part(i64 %v6, i64 0)
  %v30 = call i64 @kex_same_number(i64 %v29, i64 3)
  %v31 = load i64, ptr @constant(true)
  %v32 = icmp eq i64 %v30, %v31
  br i1 %v32, label %l13, label %l12
l13:
  %v33 = call i64 @kex_part(i64 %v6, i64 1)
  %v34 = call i64 @kex_is_cons(i64 %v33)
  %v35 = load i64, ptr @constant(true)
  %v36 = icmp eq i64 %v34, %v35
  br i1 %v36, label %l14, label %l12
l14:
  %v37 = call i64 @kex_part(i64 %v33, i64 1)
  %v38 = call i64 @kex_is_cons(i64 %v37)
  %v39 = load i64, ptr @constant(true)
  %v40 = icmp eq i64 %v38, %v39
  br i1 %v40, label %l15, label %l12
l15:
  %v41 = call i64 @kex_part(i64 %v37, i64 0)
  %v42 = call i64 @kex_part(i64 %v37, i64 1)
  %v43 = load i64, ptr @constant([])
  %v44 = icmp eq i64 %v42, %v43
  br i1 %v44, label %l16, label %l12
l16:
  br label %l10
l12:
  br label %l10
l17:
  call void @kex_no_clause()
  unreachable
l10:
  %v45 = phi i64 [ 25, %l9 ], [ %v41, %l16 ], [ 1, %l12 ]
  %v46 = call tailcc i64 @"kex_lists:map/List__block0/1"(i64 %v7)
  %v47 = call i64 @kex_cons(i64 %v45, i64 %v46)
  ret i64 %v47
l3:
  call void @kex_no_clause()
  unreachable
l18:
  call void @kex_no_clause()
  unreachable
}

