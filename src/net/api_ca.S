/* Public ISRG Root X1 certificate. Include the NUL required for PEM parsing. */
	.section .rodata
	.global hikari_api_ca_pem
	.type hikari_api_ca_pem, @object
hikari_api_ca_pem:
	.incbin HIKARI_API_CA_PEM
	.byte 0
	.size hikari_api_ca_pem, . - hikari_api_ca_pem

	.global hikari_media_ca_pem
hikari_media_ca_pem:
	.incbin HIKARI_GTS_CA_PEM
	.incbin HIKARI_GLOBALSIGN_CA_PEM
	.byte 0
