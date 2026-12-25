func inner[T: impl ForwardMakeable]() -> void:
	pass

func outer[T]() -> void:
	inner::T()

func test() -> void:
	pass
