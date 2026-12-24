; The script the launcher loads in the oracle: the functions that `functions`
; and `call` answer about. No #Warn directive: not every v2 takes "#Warn Off".

#NoTrayIcon

soma(a, b)
{
	return Number(a) + Number(b)
}

nome()
{
	return "ana"
}

vari(a, b := 1, c*)
{
	return a . "|" . b . "|" . c.Length
}

objeto()
{
	return {a: 1}
}
