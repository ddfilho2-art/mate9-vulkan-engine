# Mate 9 Vulkan Engine — R10: Swapchain e apresentação real

## Base e escopo

- Branch de trabalho: `bringup/mate9-r10-swapchain-present`
- Base: R9 Android WSI/AHardwareBuffer.
- Dispositivo-alvo: Huawei Mate 9 MHA-AL00, Hi3660/Kirin 960, Mali-G71 MP8, Android 9/API 28, kernel 4.9.148.
- Execução: processo normal do aplicativo, sem root e sem substituir o Vulkan global do Android.
- Não alterar nem incorporar o projeto Mate 9 Performance Engine.

## Evidência anterior que não deve ser repetida

R7 já validou DMA-BUF e AHardwareBuffer (alocação/importação, binding, acesso GPU e leitura de padrões).
R8 identificou a ausência das extensões WSI no ICD direto.
R9, no aparelho, passou 15 verificações: carregamento do ICD, extensões `VK_KHR_surface`, `VK_KHR_android_surface`, `VK_KHR_swapchain`, criação real de `VkSurfaceKHR`, consultas de capabilities/formats/present modes, criação de `VkDevice` com swapchain e resolução dos ponteiros de função.

R9 ainda NÃO provou criação de `VkSwapchainKHR`, aquisição, submissão de trabalho na imagem de swapchain nem apresentação de quadros.

## Objetivo R10

Executar um ciclo completo de apresentação Android com o backend experimental AHardwareBuffer → cópia CPU → ANativeWindow. Nesta fase, priorizar correção e evidência, não desempenho ou zero-copy.

## Fases obrigatórias

### R10-A — negociar parâmetros reais
1. Revalidar surface capabilities, formatos, present modes e suporte da família de fila.
2. Escolher somente parâmetros anunciados pelo próprio driver/surface:
   - formato RGBA8 UNORM e espaço de cor anunciado;
   - FIFO;
   - extent atual da superfície (sem assumir resolução fixa);
   - quantidade de imagens dentro de minImageCount/maxImageCount;
   - usage limitado a COLOR_ATTACHMENT e/ou TRANSFER_DST conforme capabilities;
   - transform e composite alpha efetivamente suportados.
3. Registrar a estrutura completa escolhida e cada VkResult.

### R10-B — criar e inspecionar swapchain
1. Chamar `vkCreateSwapchainKHR` e registrar VkResult.
2. Consultar quantidade de imagens com `vkGetSwapchainImagesKHR` (duas chamadas: count e dados).
3. Validar handles não nulos, quantidade coerente e ausência de duplicatas inesperadas.
4. Consultar propriedades/requisitos de cada imagem quando permitido pelo backend.
5. Destruir swapchain em todos os caminhos de erro, sem double-free.

### R10-C — primeiro quadro determinístico
1. Adquirir imagem com timeout finito usando `vkAcquireNextImageKHR`.
2. Tratar corretamente SUCCESS, SUBOPTIMAL, TIMEOUT, NOT_READY, OUT_OF_DATE e SURFACE_LOST; não transformar resultados não executados em PASS.
3. Gerar um padrão de teste simples e inequívoco (faixas/quadrantes RGBA) na imagem adquirida.
4. Submeter o trabalho na fila gráfica com sincronização explícita e validar o VkResult da submissão.
5. Apresentar com `vkQueuePresentKHR`; registrar resultado por imagem e por quadro.
6. Esperar/reciclar semáforos e fences de acordo com o ciclo Vulkan, evitando reutilização prematura.

### R10-D — estabilidade e ciclo de vida
- 1 quadro inicial, depois 10, 100 e 500 quadros.
- Registrar tempo por fase, média/mediana/p95, timeout, erros e sequência de VkResult.
- Testar pausa/retomada e destruição/recriação da SurfaceView.
- Recriar swapchain após mudança de extent ou OUT_OF_DATE.
- Encerrar com destruição ordenada: swapchain, sincronização, command pool/buffers, device, surface e instance.
- Verificar crescimento de descritores FD e memória ao longo dos ciclos, quando observável sem root.

## Instrumentação do relatório

Cada etapa deve registrar:
- PASS / FAIL / BLOCKED;
- VkResult numérico e nome simbólico;
- parâmetros de entrada e saída relevantes;
- duração em milissegundos;
- índice do quadro e índice da imagem;
- motivo de bloqueio ou erro, sem mascarar falhas.

Resumo final obrigatório:
- swapchain criada: sim/não;
- número de imagens;
- imagens adquiridas;
- submissões concluídas;
- chamadas de present;
- apresentações retornadas como SUCCESS/SUBOPTIMAL;
- quadros efetivamente aceitos pelo caminho de present;
- erros, timeouts e recriações;
- estabilidade por 10/100/500 quadros.

Atenção: retorno SUCCESS de `vkQueuePresentKHR` comprova aceitação da operação pelo caminho Vulkan/WSI, mas não prova sozinho que o painel exibiu fisicamente cada quadro. O relatório deve distinguir apresentação aceita de confirmação visual. A confirmação visual será feita com um padrão de cores visível no próprio aparelho ou por captura externa, se disponível.

## Critérios de conclusão

- **R10 básico aprovado:** swapchain criada, imagens enumeradas, ao menos uma imagem adquirida, trabalho submetido e `vkQueuePresentKHR` retorna SUCCESS/SUBOPTIMAL sem crash.
- **R10 estabilidade aprovado:** 100 e depois 500 quadros sem falha, sem deadlock e sem crescimento anormal de FDs/memória.
- **R10 visual aprovado:** padrão de cores realmente visível na tela do Mate 9.
- **Não aprovado:** qualquer falha será preservada com VkResult e log nativo; não declarar PASS por mera presença de ponteiros de função.

## Limite desta fase

O backend R9 usa sincronização conservadora e cópia CPU do AHardwareBuffer para ANativeWindow. Não medir FPS como resultado de desempenho, não alegar zero-copy e não otimizar antes de demonstrar correção. O caminho de apresentação nativo/zero-copy será uma fase posterior.


## Implementação inicial no APK R10

O primeiro caminho implementado no APK é uma apresentação serial e conservadora, adequada ao backend experimental do R9:

1. Recarrega o ICD PanVK privado e cria a instância com as duas extensões WSI Android.
2. Cria uma nova VkSurfaceKHR para a SurfaceView.
3. Consulta capacidades, formatos, FIFO e família de fila; seleciona apenas parâmetros anunciados.
4. Cria o dispositivo lógico com VK_KHR_swapchain.
5. Cria VkSwapchainKHR e enumera os handles das imagens.
6. Adquire uma imagem, grava uma transição para TRANSFER_DST_OPTIMAL, limpa a imagem com uma cor RGBA e transiciona para PRESENT_SRC_KHR.
7. Submete o command buffer, espera um fence com timeout finito e chama vkQueuePresentKHR.
8. Aguarda a fila ociosa antes de reutilizar o command buffer/fence e a imagem; repete os níveis cumulativos 1, 10, 100 e 500.

### Sincronização deliberadamente conservadora

O R9 Android AHB WSI backend usa um caminho síncrono de cópia CPU para ANativeWindow e chama DeviceWaitIdle no callback de apresentação. Além disso, a implementação Mesa WSI pode sinalizar semáforos de aquisição por meio de tipos de sincronização suportados pelo dispositivo. Até confirmar esse contrato específico no PanVK/Kbase do Mate 9, o primeiro teste passa VK_NULL_HANDLE para o semáforo/fence de aquisição e não usa semáforos de espera na apresentação. A submissão GPU é aguardada explicitamente por fence, antes de vkQueuePresentKHR, e a fila é aguardada ociosa antes da próxima iteração.

Isso é permitido pela API Vulkan quando os parâmetros de sincronização são opcionais, e evita bloquear a fila por um semáforo de aquisição que o backend experimental talvez ainda não sinalize. Não é a configuração de sincronização de alto desempenho. Depois da primeira apresentação estável, podemos fazer uma rodada separada para semáforos e sincronização assíncrona.

### Critério de evidência

O relatório separa aquisição, submissão, chamada de present e resultados SUCCESS/SUBOPTIMAL. Um vkQueuePresentKHR bem-sucedido comprova aceitação pelo caminho WSI, não confirma por si só a varredura física do painel. O teste alterna vermelho, verde, azul, branco e preto em tela cheia para inspeção visual.

O APK usa o application ID isolado com.ddfilho2.mate9vulkan.surfaceprobe.r10present, preservando a instalação R8 como referência.
