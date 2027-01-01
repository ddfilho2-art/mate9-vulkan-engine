# R14 — Alpha blending com validação numérica

R14 preserva o teste R13 e adiciona um teste isolado de blending no pipeline gráfico PanVK.

## O que o teste executa
- Reutiliza a infraestrutura R13 de Android Surface, VkSurfaceKHR, swapchain e textura amostrada.
- Usa shader de fragmento R14 que mantém o RGB da textura e emite alpha 0,5.
- Ativa blending padrão de cor: SRC_ALPHA / ONE_MINUS_SRC_ALPHA, operação ADD.
- Configura canal alpha separadamente: ONE / ZERO, operação ADD.
- Renderiza em imagem offscreen RGBA8 com clear preto opaco.
- Copia a saída da GPU para memória host-visible e compara oito amostras.
- Executa os checkpoints de apresentação 1/10/100/500, sem alterar R13.

## Valores esperados
Sobre clear preto:
- Vermelho -> (128,0,0,128)
- Verde -> (0,128,0,128)
- Azul -> (0,0,128,128)
- Amarelo -> (128,128,0,128)
- Preto -> (0,0,0,128), pois o shader emite alpha 0,5 e o estágio alpha usa ONE / ZERO (preserva o alpha do fragmento).
- Branco -> (128,128,128,128)

Tolerância: 2 por canal.

## Limites
O backend WSI continua sendo AHardwareBuffer -> cópia CPU -> ANativeWindow. Este teste verifica blending no pipeline e readback offscreen; não mede FPS, não demonstra zero-copy e não valida ainda depth testing, vertex/index buffers ou múltiplas texturas.
