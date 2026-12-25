apt_install libicu76 libssl3t64 zlib1g libstdc++6 libgssapi-krb5-2
fetch https://dot.net/v1/dotnet-install.sh /tmp/dotnet-install.sh
bash /tmp/dotnet-install.sh --channel 10.0 --install-dir /opt/dotnet --no-path
rm -f /tmp/dotnet-install.sh
ln -sf /opt/dotnet/dotnet /usr/local/bin/dotnet
# W^X double mapping does not work under proot; no telemetry; tools in ~/.dotnet/tools
profile csharp 'export DOTNET_ROOT=/opt/dotnet DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 DOTNET_SKIP_FIRST_TIME_EXPERIENCE=1 DOTNET_EnableWriteXorExecute=0 DOTNET_GENERATE_ASPNET_CERTIFICATE=false DOTNET_ROLL_FORWARD=Major MSBUILDTERMINALLOGGER=off PATH="$PATH:$HOME/.dotnet/tools"'
# csharp-ls 0.29+ needs .NET 11; 0.28.0 is the last release for .NET 10 (LTS)
dotnet tool uninstall --global csharp-ls >/dev/null 2>&1 || true
dotnet tool install --global csharp-ls --version 0.28.0
