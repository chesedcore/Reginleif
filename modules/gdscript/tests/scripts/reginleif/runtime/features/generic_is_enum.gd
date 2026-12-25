enum Shade { RED, GREEN }

func is_a[T](value: Variant) -> bool:
	return value is T

func test():
	var good: Variant = 1
	var bad: Variant = 99
	print(good is Shade)
	print(bad is Shade)
	print(is_a::[Shade](good))
	print(is_a::[Shade](bad))
	print(is_a::[int](bad))
