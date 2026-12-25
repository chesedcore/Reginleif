func inner[T: impl ForwardMakeable + ForwardCounted]() -> void:
	pass

func outer[T: impl ForwardMakeable]() -> void:
	inner::T()

func test() -> void:
	pass
