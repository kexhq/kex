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
  %v14 = load i64, ptr @constant([])
  %v15 = call i64 @kex_cons(i64 5, i64 %v14)
  %v16 = call i64 @kex_cons(i64 3, i64 %v15)
  %v17 = load i64, ptr @constant([])
  %v18 = call i64 @kex_cons(i64 7, i64 %v17)
  %v19 = call i64 @kex_cons(i64 5, i64 %v18)
  %v20 = call i64 @kex_cons(i64 3, i64 %v19)
  %v21 = load i64, ptr @constant([])
  %v22 = call i64 @kex_cons(i64 %v20, i64 %v21)
  %v23 = call i64 @kex_cons(i64 %v16, i64 %v22)
  %v24 = load i64, ptr @constant(lists.kex:20:39)
  %v25 = call i64 @kex_value_enter(i64 %v24)
  %v26 = call tailcc i64 @"kex_lists:map/List__block0/1"(i64 %v23)
  %v27 = call i64 @kex_value_leave(i64 %v25, i64 %v26)
  %v28 = ptrtoint ptr @block.1 to i64
  %v29 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v29, i64 0, i64 %v28)
  call void @kex_set_part(i64 %v29, i64 1, i64 1)
  %v30 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v30, i64 0, i64 %v29)
  %v31 = load i64, ptr @constant(lists.kex:20:15)
  %v32 = call i64 @kex_value_enter(i64 %v31)
  %v33 = load i64, ptr @constant(#{})
  %v34 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v27, i64 %v30, i64 %v33)
  %v35 = call i64 @kex_value_leave(i64 %v32, i64 %v34)
  %v36 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v35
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

define internal tailcc i64 @"kex_lists:doubled into/2"(i64 %p0, i64 %p1) {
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
  %v9 = call i64 @kex_mul(i64 %v7, i64 5, ptr null, i64 0)
  %v10 = load i64, ptr @constant([])
  %v11 = call i64 @kex_cons(i64 %v9, i64 %v10)
  %v12 = call i64 @kex_list_fillRest(i64 %p1, i64 %v11)
  %v13 = musttail call tailcc i64 @"kex_lists:doubled into/2"(i64 %v8, i64 %v11)
  ret i64 %v13
l3:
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
}

define internal tailcc i64 @"kex_lists:map/List__block0 into/2"(i64 %p0, i64 %p1) {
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
  %v9 = call i64 @kex_is_cons(i64 %v7)
  %v10 = load i64, ptr @constant(true)
  %v11 = icmp eq i64 %v9, %v10
  br i1 %v11, label %l4, label %l5
l4:
  %v12 = call i64 @kex_part(i64 %v7, i64 0)
  %v13 = call i64 @kex_same_number(i64 %v12, i64 3)
  %v14 = load i64, ptr @constant(true)
  %v15 = icmp eq i64 %v13, %v14
  br i1 %v15, label %l6, label %l5
l6:
  %v16 = call i64 @kex_part(i64 %v7, i64 1)
  %v17 = call i64 @kex_is_cons(i64 %v16)
  %v18 = load i64, ptr @constant(true)
  %v19 = icmp eq i64 %v17, %v18
  br i1 %v19, label %l7, label %l5
l7:
  %v20 = call i64 @kex_part(i64 %v16, i64 0)
  %v21 = call i64 @kex_same_number(i64 %v20, i64 5)
  %v22 = load i64, ptr @constant(true)
  %v23 = icmp eq i64 %v21, %v22
  br i1 %v23, label %l8, label %l5
l8:
  %v24 = call i64 @kex_part(i64 %v16, i64 1)
  %v25 = load i64, ptr @constant([])
  %v26 = icmp eq i64 %v24, %v25
  br i1 %v26, label %l9, label %l5
l9:
  br label %l10
l5:
  %v27 = call i64 @kex_is_cons(i64 %v7)
  %v28 = load i64, ptr @constant(true)
  %v29 = icmp eq i64 %v27, %v28
  br i1 %v29, label %l11, label %l12
l11:
  %v30 = call i64 @kex_part(i64 %v7, i64 0)
  %v31 = call i64 @kex_same_number(i64 %v30, i64 3)
  %v32 = load i64, ptr @constant(true)
  %v33 = icmp eq i64 %v31, %v32
  br i1 %v33, label %l13, label %l12
l13:
  %v34 = call i64 @kex_part(i64 %v7, i64 1)
  %v35 = call i64 @kex_is_cons(i64 %v34)
  %v36 = load i64, ptr @constant(true)
  %v37 = icmp eq i64 %v35, %v36
  br i1 %v37, label %l14, label %l12
l14:
  %v38 = call i64 @kex_part(i64 %v34, i64 1)
  %v39 = call i64 @kex_is_cons(i64 %v38)
  %v40 = load i64, ptr @constant(true)
  %v41 = icmp eq i64 %v39, %v40
  br i1 %v41, label %l15, label %l12
l15:
  %v42 = call i64 @kex_part(i64 %v38, i64 0)
  %v43 = call i64 @kex_part(i64 %v38, i64 1)
  %v44 = load i64, ptr @constant([])
  %v45 = icmp eq i64 %v43, %v44
  br i1 %v45, label %l16, label %l12
l16:
  br label %l10
l12:
  br label %l10
l10:
  %v46 = phi i64 [ 25, %l9 ], [ %v42, %l16 ], [ 1, %l12 ]
  %v47 = load i64, ptr @constant([])
  %v48 = call i64 @kex_cons(i64 %v46, i64 %v47)
  %v49 = call i64 @kex_list_fillRest(i64 %p1, i64 %v48)
  %v50 = musttail call tailcc i64 @"kex_lists:map/List__block0 into/2"(i64 %v8, i64 %v48)
  ret i64 %v50
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_lists:doubled/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_lists:doubled into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

define internal tailcc i64 @"kex_lists:map/List__block0/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_lists:map/List__block0 into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

