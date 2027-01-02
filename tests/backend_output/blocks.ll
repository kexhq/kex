define internal tailcc i64 @"kex_blocks:main/0"() {
entry:
  %v0 = load i64, ptr @constant([])
  %v1 = call i64 @kex_cons(i64 5, i64 %v0)
  %v2 = call i64 @kex_cons(i64 3, i64 %v1)
  %v3 = load i64, ptr @constant(blocks.kex:15:27)
  %v4 = call i64 @kex_value_enter(i64 %v3)
  %v5 = call tailcc i64 @"kex_blocks:map/List__block0/1"(i64 %v2)
  %v6 = call i64 @kex_value_leave(i64 %v4, i64 %v5)
  %v7 = ptrtoint ptr @block.0 to i64
  %v8 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v8, i64 0, i64 %v7)
  call void @kex_set_part(i64 %v8, i64 1, i64 1)
  %v9 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v9, i64 0, i64 %v8)
  %v10 = load i64, ptr @constant(blocks.kex:15:15)
  %v11 = call i64 @kex_value_enter(i64 %v10)
  %v12 = load i64, ptr @constant(#{})
  %v13 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v6, i64 %v9, i64 %v12)
  %v14 = call i64 @kex_value_leave(i64 %v11, i64 %v13)
  %v15 = load i64, ptr @constant([])
  %v16 = call i64 @kex_cons(i64 5, i64 %v15)
  %v17 = call i64 @kex_cons(i64 3, i64 %v16)
  %v18 = load i64, ptr @constant(blocks.kex:16:26)
  %v19 = call i64 @kex_value_enter(i64 %v18)
  %v20 = call tailcc i64 @"kex_blocks:map/List__block1/1"(i64 %v17)
  %v21 = call i64 @kex_value_leave(i64 %v19, i64 %v20)
  %v22 = load i64, ptr @constant(blocks.kex:16:39)
  %v23 = call i64 @kex_value_enter(i64 %v22)
  %v24 = call tailcc i64 @"kex_blocks:map/List__block2/1"(i64 %v21)
  %v25 = call i64 @kex_value_leave(i64 %v23, i64 %v24)
  %v26 = ptrtoint ptr @block.1 to i64
  %v27 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v27, i64 0, i64 %v26)
  call void @kex_set_part(i64 %v27, i64 1, i64 1)
  %v28 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v28, i64 0, i64 %v27)
  %v29 = load i64, ptr @constant(blocks.kex:16:15)
  %v30 = call i64 @kex_value_enter(i64 %v29)
  %v31 = load i64, ptr @constant(#{})
  %v32 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v25, i64 %v28, i64 %v31)
  %v33 = call i64 @kex_value_leave(i64 %v30, i64 %v32)
  %v34 = load i64, ptr @constant([])
  %v35 = call i64 @kex_cons(i64 7, i64 %v34)
  %v36 = call i64 @kex_cons(i64 5, i64 %v35)
  %v37 = call i64 @kex_cons(i64 3, i64 %v36)
  %v38 = call tailcc i64 @"kex_blocks:counted/1"(i64 %v37)
  %v39 = ptrtoint ptr @block.2 to i64
  %v40 = call i64 @kex_closure(i64 2)
  call void @kex_set_part(i64 %v40, i64 0, i64 %v39)
  call void @kex_set_part(i64 %v40, i64 1, i64 1)
  %v41 = call i64 @kex_tuple(i64 1)
  call void @kex_set_part(i64 %v41, i64 0, i64 %v40)
  %v42 = load i64, ptr @constant(blocks.kex:17:15)
  %v43 = call i64 @kex_value_enter(i64 %v42)
  %v44 = load i64, ptr @constant(#{})
  %v45 = call tailcc i64 @"Kex.IO:printLine/3"(i64 %v38, i64 %v41, i64 %v44)
  %v46 = call i64 @kex_value_leave(i64 %v43, i64 %v45)
  %v47 = call i64 @kex_test_maybe_print_summary()
  ret i64 %v46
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

define internal tailcc i64 @"kex_blocks:map/List__block0 into/2"(i64 %p0, i64 %p1) {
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
  %v9 = call i64 @kex_add(i64 %v7, i64 11, ptr null, i64 0)
  %v10 = call i64 @kex_add(i64 %v9, i64 11, ptr null, i64 0)
  %v11 = load i64, ptr @constant([])
  %v12 = call i64 @kex_cons(i64 %v10, i64 %v11)
  %v13 = call i64 @kex_list_fillRest(i64 %p1, i64 %v12)
  %v14 = musttail call tailcc i64 @"kex_blocks:map/List__block0 into/2"(i64 %v8, i64 %v12)
  ret i64 %v14
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @"kex_blocks:map/List__block1 into/2"(i64 %p0, i64 %p1) {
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
  %v9 = ptrtoint ptr @block.3 to i64
  %v10 = call i64 @kex_closure(i64 3)
  call void @kex_set_part(i64 %v10, i64 0, i64 %v9)
  call void @kex_set_part(i64 %v10, i64 1, i64 1)
  call void @kex_set_part(i64 %v10, i64 2, i64 %v7)
  %v11 = load i64, ptr @constant([])
  %v12 = call i64 @kex_cons(i64 %v10, i64 %v11)
  %v13 = call i64 @kex_list_fillRest(i64 %p1, i64 %v12)
  %v14 = musttail call tailcc i64 @"kex_blocks:map/List__block1 into/2"(i64 %v8, i64 %v12)
  ret i64 %v14
l3:
  call void @kex_no_clause()
  unreachable
}

define internal tailcc i64 @block.3(i64 %self, i64 %p0) {
entry:
  %v0 = call i64 @kex_part(i64 %self, i64 2)
  %v1 = call i64 @kex_add(i64 %p0, i64 %v0, ptr null, i64 0)
  ret i64 %v1
}

define internal tailcc i64 @"kex_blocks:map/List__block2 into/2"(i64 %p0, i64 %p1) {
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
  %v9 = call tailcc i64 @"kex_blocks:twice/2"(i64 3, i64 %v7)
  %v10 = load i64, ptr @constant([])
  %v11 = call i64 @kex_cons(i64 %v9, i64 %v10)
  %v12 = call i64 @kex_list_fillRest(i64 %p1, i64 %v11)
  %v13 = musttail call tailcc i64 @"kex_blocks:map/List__block2 into/2"(i64 %v8, i64 %v11)
  ret i64 %v13
l3:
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
}

define internal tailcc i64 @"kex_blocks:map/List__block0/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_blocks:map/List__block0 into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

define internal tailcc i64 @"kex_blocks:map/List__block1/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_blocks:map/List__block1 into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

define internal tailcc i64 @"kex_blocks:map/List__block2/1"(i64 %p0) {
entry:
  %v0 = load i64, ptr @constant(None)
  %v1 = load i64, ptr @constant([])
  %v2 = call i64 @kex_cons(i64 %v0, i64 %v1)
  %v3 = call tailcc i64 @"kex_blocks:map/List__block2 into/2"(i64 %p0, i64 %v2)
  %v4 = call i64 @kex_list_filledRest(i64 %v2)
  ret i64 %v4
}

