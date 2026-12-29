func test():
	var number := 1
	var text := number.tg_echo("a")
	print(text)
	var wrapped := number.tg_wrap(2)
	print(wrapped)
	print(wrapped.get_typed_builtin() == TYPE_INT)
