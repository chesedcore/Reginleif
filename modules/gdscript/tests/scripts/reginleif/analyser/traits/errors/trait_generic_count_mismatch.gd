trait TgCountMismatch

func tg_count_pick[T](value: T) -> T

impl TgCountMismatch for int:
	func tg_count_pick[T, U](value: T) -> T:
		return value
