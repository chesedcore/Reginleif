func pass_through(value: Variant) -> impl IsCheckCounted:
	return value

func test():
	print(pass_through("a"))
