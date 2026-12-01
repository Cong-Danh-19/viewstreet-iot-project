@echo off
setlocal EnableExtensions
chcp 65001 >nul
title Viewstreets IoT - Khoi dong Docker & Web
cd /d "%~dp0"

echo ========================================================
echo   Viewstreets IoT Platform: Build Docker ^& Khoi tao Web
echo ========================================================
echo.

rem 1. Kiem tra file .env (docker-compose.yml yeu cau env_file: .env)
if not exist ".env" (
  if exist ".env.example" (
    echo [Thong bao] Chua co file .env, dang tao tu .env.example...
    copy /y ".env.example" ".env" >nul
    echo [Luu y] Hay cap nhat AIO_USERNAME va AIO_KEY trong file .env neu can ket noi Adafruit IO.
  ) else (
    echo [LOI] Thieu file .env trong thu muc du an!
    pause
    exit /b 1
  )
)

rem 2. Kiem tra Docker CLI
where docker >nul 2>nul
if errorlevel 1 (
  echo [LOI] Chua cai dat Docker Desktop! Tai tai: https://www.docker.com/products/docker-desktop/
  pause
  exit /b 1
)

rem 3. Kiem tra Docker Engine dang chay (tu dong mo Docker Desktop neu dang tat)
docker info >nul 2>nul
if errorlevel 1 (
  echo [Thong bao] Docker Engine chua chay. Dang thu khoi dong Docker Desktop...
  if exist "%ProgramFiles%\Docker\Docker\Docker Desktop.exe" (
    start "" "%ProgramFiles%\Docker\Docker\Docker Desktop.exe"
  ) else (
    echo [LOI] Hay mo ung dung Docker Desktop truoc roi chay lai start.bat!
    pause
    exit /b 1
  )
  echo Dang doi Docker Engine san sang ^(toi da 60 giay^)...
  set "DOCKER_READY=0"
  for /l %%i in (1,1,30) do (
    docker info >nul 2>nul && (
      set "DOCKER_READY=1"
      goto :docker_ok
    )
    timeout /t 2 /nobreak >nul
  )
  echo [LOI] Docker Desktop chua san sang sau 60 giay. Hay doi Docker khoi dong xong roi chay lai.
  pause
  exit /b 1
)

:docker_ok
rem 4. Xac dinh lenh docker compose (V2 hoac V1)
set "COMPOSE_CMD=docker compose"
docker compose version >nul 2>nul
if errorlevel 1 (
  where docker-compose >nul 2>nul
  if errorlevel 1 (
    echo [LOI] Khong tim thay lenh "docker compose" hoac "docker-compose".
    pause
    exit /b 1
  )
  set "COMPOSE_CMD=docker-compose"
)

rem 5. Build image va khoi chay cac container (postgres, influxdb, web)
echo [1/3] Dang build Docker image va khoi chay cac dich vu ^(postgres, influxdb, web^)...
%COMPOSE_CMD% up -d --build
if errorlevel 1 (
  echo.
  echo [LOI] Qua trinh build hoac khoi chay Docker that bai!
  pause
  exit /b 1
)

rem 6. Doi Web Server phan hoi tai /api/health
echo.
echo [2/3] Dang doi Viewstreets Web khoi tao tai http://localhost:3000/api/health ...
for /l %%i in (1,1,45) do (
  powershell -NoProfile -Command "try { $r = Invoke-WebRequest -UseBasicParsing http://localhost:3000/api/health -TimeoutSec 2; if ($r.StatusCode -eq 200) { exit 0 } else { exit 1 } } catch { exit 1 }" >nul 2>nul && goto :web_ready
  timeout /t 1 /nobreak >nul
)

echo [Canh bao] Web chua phan hoi sau 45 giay. Kiem tra log container web:
%COMPOSE_CMD% logs --tail=30 web
echo.
pause
goto :open_browser

:web_ready
echo [OK] Dich vu Web da san sang!

:open_browser
echo.
echo [3/3] Dang mo giao dien Web Dashboard...
start "" "http://localhost:3000"

echo.
echo ========================================================
echo   He thong Viewstreets IoT dang hoat dong:
echo   - Web Dashboard : http://localhost:3000
echo   - InfluxDB UI   : http://localhost:8086
echo   - PostgreSQL    : localhost:5432
echo   - Xem log Web   : %COMPOSE_CMD% logs -f web
echo   - Tat he thong  : %COMPOSE_CMD% down
echo ========================================================
echo.
%COMPOSE_CMD% ps
echo.
timeout /t 5
