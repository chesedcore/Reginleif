var member: impl IsCheckCounted

func echo(value: impl IsCheckCounted) -> impl IsCheckCounted:
	return value

func test():
	var raw: Variant = 3
	var local: impl IsCheckCounted = raw
	member = raw
	print(local)
	print(member)
	print(echo(raw))

	var nothing: Variant = null
	local = nothing
	print(local)
