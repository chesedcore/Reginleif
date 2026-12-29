trait TgEchoer

func tg_echo[T](value: T) -> T
func tg_wrap[T](value: T) -> Array[T]

impl TgEchoer for int:
	func tg_echo[T](value: T) -> T:
		print(value is T)
		return value

	func tg_wrap[T](value: T) -> Array[T]:
		var out: Array[T] = [value]
		return out
