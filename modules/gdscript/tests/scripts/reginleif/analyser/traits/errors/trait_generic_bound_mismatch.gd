trait TgBoundMismatch

func tg_bound_pick[T: Node](value: T) -> T

impl TgBoundMismatch for int:
	func tg_bound_pick[T: Resource](value: T) -> T:
		return value
