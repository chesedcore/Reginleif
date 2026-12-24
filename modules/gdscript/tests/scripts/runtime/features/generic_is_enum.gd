enum Color { RED, GREEN }

func is_a[T](value: Variant) -> bool:
	return value is T

func test():
	var good: Variant = 1
	var bad: Variant = 99
	print(good is Color)
	print(bad is Color)
	print(is_a::[Color](good))
	print(is_a::[Color](bad))
	print(is_a::[int](bad))
