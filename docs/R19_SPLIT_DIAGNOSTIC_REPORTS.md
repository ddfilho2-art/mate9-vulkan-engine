# R19 — Exportação de relatórios por grupo

R19 preserva a bateria integrada R18 e altera a forma de exportar os resultados para evitar um único TXT excessivamente grande.

## Comportamento

O botão fixo inferior passa a gerar um ZIP com:
- `00_INDICE_E_RESUMO.txt`: identificação do aparelho, contagem de marcadores e índice dos arquivos.
- `LEIA-ME.txt`: instrução de envio.
- `01_DISPOSITIVO_ANDROID.txt`: build, ABI, CPU, memória, EGL/GLES, bibliotecas e limitações.
- `03_KBASE_EXEC_VA.txt`: negociação Kbase, propriedades da GPU e auditoria EXEC_VA.
- `04_AHB_DMABUF_BLOB.txt`: AHardwareBuffer, DMA-BUF e BLOB.
- `05_WSI_SURFACE_SWAPCHAIN.txt`: Surface, WSI, BufferQueue, swapchain e apresentação.
- `06_GPU_COMPUTE_GRAPHICS.txt`: compute, pipelines, textura, readback, blending e depth.
- `08_LOGS_MESA_PANVK.txt`: logs internos Mesa/PanVK capturados.
- `99_OUTROS_CONTEXTO.txt`: qualquer trecho não classificado.

Os grupos são montados a partir dos separadores de seção do relatório. Todo o conteúdo original é mantido; nenhum trecho é descartado. Seções não reconhecidas vão para o arquivo de contexto.

## Fluxo recomendado

1. Executar uma única vez a bateria integrada R18/R17.
2. Tocar em **GERAR RELATÓRIOS SEPARADOS (ZIP)**.
3. Salvar o ZIP no armazenamento.
4. Extrair o ZIP no Android ou computador.
5. Enviar primeiro `00_INDICE_E_RESUMO.txt`.
6. Enviar apenas o TXT do grupo solicitado para investigar o próximo problema.

O relatório TXT completo e os controles antigos de resumo/compartilhamento continuam disponíveis.

## Limites

A separação é temática, não uma validação adicional do driver. O resultado técnico continua sendo determinado pelos gates da bateria integrada. O driver PanVK R17 não foi modificado nesta revisão.
