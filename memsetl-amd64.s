TEXT _memsetl(SB),1,$0
	CLD
	MOVQ	RARG, DI
	MOVL	c+8(FP), AX
	MOVQ	n+16(FP), CX
	MOVQ	CX, DX

	/* set vlongs at a time */
	MOVL	AX, BX
	SHLQ	$32, BX
	ORQ	BX, AX
	SHRQ	$1, CX
	REP;	STOSQ

	/* then finish with a long if necessary */
	ANDQ	$1, DX
	JEQ	done
	MOVL	AX, (DI)
done:
	RET
