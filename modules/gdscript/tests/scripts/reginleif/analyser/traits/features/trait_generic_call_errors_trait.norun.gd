trait TgPicker

func tg_pick[T](a: T, b: T) -> void
func tg_make[T]() -> void
func tg_plain() -> void
func tg_only_nodes[T: Node]() -> void

impl TgPicker for int:
	func tg_pick[T](a: T, b: T) -> void:
		print(a, b)

	func tg_make[T]() -> void:
		pass

	func tg_plain() -> void:
		pass

	func tg_only_nodes[T: Node]() -> void:
		pass
