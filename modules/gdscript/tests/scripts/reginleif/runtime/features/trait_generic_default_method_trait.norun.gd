trait TgDefaultTester

func tg_default_is[T](value: Variant) -> bool:
	return value is T

impl TgDefaultTester for Node {}
