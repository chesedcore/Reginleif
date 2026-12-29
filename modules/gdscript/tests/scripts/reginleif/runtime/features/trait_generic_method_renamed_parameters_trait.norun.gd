trait TgChecker

func tg_check[T, U](first: Variant, second: Variant) -> void

impl TgChecker for int:
	func tg_check[U, T](first: Variant, second: Variant) -> void:
		print(first is U)
		print(second is T)
