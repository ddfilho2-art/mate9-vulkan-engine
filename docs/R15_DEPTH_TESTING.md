# R15 — Depth testing, geometria 3D e oclusão

R15 é uma branch independente derivada do R14.1. Mantém o caminho de apresentação WSI já validado e acrescenta uma bateria offscreen com attachment de profundidade real.

## Teste de profundidade
- Aloca imagem depth dedicada no tamanho do render target; seleciona D16_UNORM, D24_UNORM_S8_UINT ou D32_SFLOAT conforme suporte do dispositivo.
- Cria image view de depth e render pass/framebuffer com dois attachments: RGBA8 e depth.
- Pipeline separado com depthTestEnable=TRUE, depthWriteEnable=TRUE e compareOp=LESS.
- Vertex shader produz dois triângulos sobrepostos em profundidades 0,25 (verde, próximo) e 0,75 (vermelho, distante).
- Desenha primeiro o triângulo verde menor; depois o vermelho maior. O teste só passa se a profundidade impedir que o triângulo distante sobrescreva a região de sobreposição, enquanto sua parte externa continua visível.
- Readback GPU->buffer host-visible verifica três pontos: sobreposição verde, região exclusiva vermelha e fundo preto.

## Critérios
- 3/3 pixels corretos, tolerância de 2/255 por canal.
- Pipeline de profundidade criado com teste e escrita habilitados e comparação LESS.
- Preservação do teste WSI: acquire/draw/submit/present até 500/500.

## Limites
A apresentação continua usando o backend R14.1 AHardwareBuffer -> cópia CPU -> ANativeWindow; não é zero-copy nem benchmark de FPS. A geometria 3D e o depth test são validados numericamente em render target offscreen, separado da imagem apresentada.
