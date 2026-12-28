; GetPipelineKeyKHR(device, info, key, function): NVIDIA drivers 610.47 to 621.47 don't restore RDI in vkGetPipelineKeyKHR
; without a pipeline

.code

GetPipelineKeyKHR PROC FRAME
	push rdi
	.pushreg rdi
	sub rsp, 20h
	.allocstack 20h
	.endprolog
	call r9
	add rsp, 20h
	pop rdi
	ret
GetPipelineKeyKHR ENDP

END
