# Sala dedicada de LimoMada3DS

Sala: **Masters - LimoMada3DS**. Conexion directa a `masters.paramada.net`, puerto UDP
`24872`, 16 plazas, sin contrasena. No se anuncia a un lobby externo ni necesita token.
Se compila del mismo codigo fuente que LimoMada3DS 1.0.1, protocolo de red 5.

Archivos de despliegue en el servidor: `/home/ubuntu/limomada-room`.
`source.tar.gz` es el archivo de fuentes correspondiente a 1.0.1 publicado en
`https://masters.paramada.net/updates/limomada/windows/LimoMada3DS-1.0.1-source.tar.gz`.
`pre-commit` se copia de `hooks/pre-commit` del repositorio original porque CMake
lo espera incluso al compilar desde un archivo de fuentes sin Git.

```sh
cd /home/ubuntu/limomada-room
sudo install -d -o 10001 -g 10001 -m 755 data
sudo ufw allow 24872/udp comment 'LimoMada3DS room'
docker compose build
docker compose up -d --wait
docker compose logs --tail=50
```

El contenedor corre sin privilegios y reinicia automaticamente tras reiniciar el
servidor. La lista de bans y el log se conservan en `data/`. Para detenerlo:
`docker compose down`. Usa el cliente del mismo fork y la opcion de conexion
directa; no es una URL HTTP ni una sala de los lobbies publicos de Citra.
