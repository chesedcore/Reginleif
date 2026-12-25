func take(_value: impl IsCheckCounted) -> void:
	pass

func test():
	var raw: Variant = "a"
	take(raw)
