define internal tailcc i64 @"kex_blocks:main/0"() {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = call i64 @kex_cons(i64 5, i64 %v0)
  %v2 = call i64 @kex_cons(i64 3, i64 %v1)
  %v3 = load i64, ptr @constant(blocks.kex:15:27)
  %v4 = call i64 @kex_value_enter(i64 %v3)
  %v5 = call tailcc i64 @"kex_blocks:map/List__block0/1"(i64 %v2)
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
  %v11 = load i64, ptr @constant(blocks.kex:15:15)
  %v12 = call i64 @kex_value_enter(i64 %v11)
  %v13 = load i64, ptr @constant(#{})
  %v14 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v7, i64 %v10, i64 %v13)
  %v15 = call i64 @kex_value_leave(i64 %v12, i64 %v14)
  br label %l1
l1:
  %v16 = phi i64 [ %v15, %l0 ]
  %v17 = load i64, ptr @constant([])
  %v18 = call i64 @kex_cons(i64 5, i64 %v17)
  %v19 = call i64 @kex_cons(i64 3, i64 %v18)
  %v20 = load i64, ptr @constant(blocks.kex:16:26)
  %v21 = call i64 @kex_value_enter(i64 %v20)
  %v22 = call tailcc i64 @"kex_blocks:map/List__block1/1"(i64 %v19)
  %v23 = call i64 @kex_value_leave(i64 %v21, i64 %v22)
  br label %l2
l2:
  %v24 = phi i64 [ %v23, %l1 ]
  %v25 = load i64, ptr @constant(blocks.kex:16:39)
  %v26 = call i64 @kex_value_enter(i64 %v25)
  %v27 = call tailcc i64 @"kex_blocks:map/List__block2/1"(i64 %v24)
  %v28 = call i64 @kex_value_leave(i64 %v26, i64 %v27)
  br label %l3
l3:
  %v29 = phi i64 [ %v28, %l2 ]
  %v30 = ptrtoint ptr @block.1 to i64
  %v31 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v31, i64 0, i64 %v30)
  call void @kex_set_part(i64 %v31, i64 1, i64 1)
  %v32 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v32, i64 0, i64 %v31)
  %v33 = load i64, ptr @constant(blocks.kex:16:15)
  %v34 = call i64 @kex_value_enter(i64 %v33)
  %v35 = load i64, ptr @constant(#{})
  %v36 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v29, i64 %v32, i64 %v35)
  %v37 = call i64 @kex_value_leave(i64 %v34, i64 %v36)
  br label %l4
l4:
  %v38 = phi i64 [ %v37, %l3 ]
  %v39 = load i64, ptr @constant([])
  %v40 = call i64 @kex_cons(i64 7, i64 %v39)
  %v41 = call i64 @kex_cons(i64 5, i64 %v40)
  %v42 = call i64 @kex_cons(i64 3, i64 %v41)
  %v43 = call tailcc i64 @"kex_blocks:counted/1"(i64 %v42)
  %v44 = ptrtoint ptr @block.2 to i64
  %v45 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v45, i64 0, i64 %v44)
  call void @kex_set_part(i64 %v45, i64 1, i64 1)
  %v46 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v46, i64 0, i64 %v45)
  %v47 = load i64, ptr @constant(blocks.kex:17:15)
  %v48 = call i64 @kex_value_enter(i64 %v47)
  %v49 = load i64, ptr @constant(#{})
  %v50 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v43, i64 %v46, i64 %v49)
  %v51 = call i64 @kex_value_leave(i64 %v48, i64 %v50)
  br label %l5
l5:
  %v52 = phi i64 [ %v51, %l4 ]
  %v53 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v52
l6:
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

define internal tailcc i64 @block.2(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_prelude_showValue(i64 %p0)
  ret i64 %v0
}

define internal tailcc i64 @"kex_blocks:map/List__block0/1"(i64 %p0) {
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
  %v8 = call i64 @kex_add(i64 %v6, i64 11, ptr null, i64 0)
  %v9 = call i64 @kex_add(i64 %v8, i64 11, ptr null, i64 0)
  %v10 = call tailcc i64 @"kex_blocks:map/List__block0/1"(i64 %v7)
  %v11 = call i64 @kex_cons(i64 %v9, i64 %v10)
  ret i64 %v11
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_blocks:map/List__block1/1"(i64 %p0) {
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
  %v8 = ptrtoint ptr @block.3 to i64
  %v9 = call i64 @kex_closure(i64 3)
  call void @kex_set_part(i64 %v9, i64 0, i64 %v8)
  call void @kex_set_part(i64 %v9, i64 1, i64 1)
  call void @kex_set_part(i64 %v9, i64 2, i64 %v6)
  %v10 = call tailcc i64 @"kex_blocks:map/List__block1/1"(i64 %v7)
  %v11 = call i64 @kex_cons(i64 %v9, i64 %v10)
  ret i64 %v11
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.3(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_part(i64 %self, i64 2)
  %v1 = call i64 @kex_add(i64 %p0, i64 %v0, ptr null, i64 0)
  ret i64 %v1
}

define internal tailcc i64 @"kex_blocks:map/List__block2/1"(i64 %p0) {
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
  %v8 = call tailcc i64 @"kex_blocks:twice/2"(i64 3, i64 %v6)
  %v9 = call tailcc i64 @"kex_blocks:map/List__block2/1"(i64 %v7)
  %v10 = call i64 @kex_cons(i64 %v8, i64 %v9)
  ret i64 %v10
l3:
  call void @kex_no_clause()
  unreachable
l4:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_blocks:counted/1"(i64 %p0) {
entry:
  %v0 = ptrtoint ptr @block.4 to i64
  %v1 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v1, i64 0, i64 %v0)
  call void @kex_set_part(i64 %v1, i64 1, i64 2)
  %v2 = ptrtoint ptr @block.5 to i64
  %v3 = call i64 @kex_closure(i64 3)
  call void @kex_set_part(i64 %v3, i64 0, i64 %v2)
  call void @kex_set_part(i64 %v3, i64 1, i64 1)
  call void @kex_set_part(i64 %v3, i64 2, i64 %p0)
  %v4 = call i64 @kex_fun_threadState(i64 %v1, i64 1, i64 %v3)
  %v5 = call i64 @kex_is_tuple(i64 %v4, i64 2)
  %v6 = load i64, ptr @constant(true)
  %v7 = icmp eq i64 %v5, %v6
  br i1 %v7, label %l0, label %l1
l0:
  %v8 = call i64 @kex_part(i64 %v4, i64 0)
  %v9 = call i64 @kex_part(i64 %v4, i64 1)
  ret i64 %v9
l1:
  %v10 = load i64, ptr @constant(blocks.kex:11:10: )
  %v11 = call i64 @kex_fun_patternMismatch(i64 %v10, i64 %v4)
  ret i64 %v11
l2:
  call void @kex_no_clause()
  unreachable
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.4(i64 %self, i64 %p0, i64 %p1) {
entry:
  %v0 = call i64 @kex_add(i64 %p1, i64 %p0, ptr null, i64 0)
  %v1 = call i64 @kex_tuple(i64 2)
  call void @kex_set_part(i64 %v1, i64 0, i64 %v0)
  call void @kex_set_part(i64 %v1, i64 1, i64 %v0)
  ret i64 %v1
}

define internal tailcc i64 @block.5(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_part(i64 %self, i64 2)
  %v1 = load i64, ptr @constant(blocks.kex:8:16)
  %v2 = call i64 @kex_value_enter(i64 %v1)
  %v3 = call tailcc i64 @"kex_prelude:each/List/2"(i64 %v0, i64 %p0)
  %v4 = call i64 @kex_value_leave(i64 %v2, i64 %v3)
  ret i64 %v4
}

define internal tailcc i64 @"kex_blocks:twice/2"(i64 %p0, i64 %p1) {
entry:
  %v0 = call ptr @kex_code(i64 %p1, i64 1)
  %v1 = call tailcc i64 %v0(i64 %p1, i64 %p0)
  %v2 = call ptr @kex_code(i64 %p1, i64 1)
  %v3 = musttail call tailcc i64 %v2(i64 %p1, i64 %v1)
  ret i64 %v3
l0:
  call void @kex_no_clause()
  unreachable
}

