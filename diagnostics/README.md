# Coleta complementar via ADB

O caminho principal é o APK em `android-app/`: ele roda no UID real do aplicativo e salva um TXT no próprio aparelho. Use este script somente como coleta adicional ou quando o APK ainda não estiver disponível.

Execute a partir da raiz do repositório em um Windows com Android Platform Tools instalado:

    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\collect-mate9-diagnostics.ps1

Se houver mais de um dispositivo ADB conectado:

    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\collect-mate9-diagnostics.ps1 -Serial SEU_SERIAL_ADB

O serial usado é o identificador retornado por adb devices, não o IMEI nem o número de série impresso na caixa.

## O que o script coleta

Propriedades públicas do build Android, kernel, ABI/CPU, resumo de memória, recursos gráficos anunciados pelo Android, strings do SurfaceFlinger, bibliotecas gráficas encontradas, módulo Kbase e metadados/permissões de /dev/mali0.

O relatório é salvo em diagnostics/output/ com data e hora.

## Segurança e privacidade

- Não usa adb root, não desbloqueia bootloader e não altera o dispositivo.
- Não lê fotos, documentos, mensagens, contas, aplicativos instalados ou armazenamento pessoal.
- Não coleta a saída completa de getprop, dumpsys ou /proc/cpuinfo; coleta somente as propriedades e linhas necessárias.
- Não muda permissões do nó Kbase e não envia dados automaticamente pela rede.
- O teste test -r / test -w reflete o UID shell, não o UID de um APK.

Depois da execução, anexe o TXT gerado nesta conversa. Não publique um relatório bruto em issue pública sem revisar os campos antes.
