func wrap(value: Variant) -> impl IsCheckCounted:
	return value

func test():
	print(wrap("a"))
