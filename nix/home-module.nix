# A Home Manager module: installs ssg, writes its config and runs it at login.
#
#   imports = [ inputs.ssg.homeModules.default ];
#   programs.ssg = {
#     enable = true;
#     config = ./init.lua;
#   };
ssgPackages:
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.programs.ssg;
  log = "${config.home.homeDirectory}/Library/Logs/ssg.log";
in
{
  options.programs.ssg = {
    enable = lib.mkEnableOption "ssg, a keyboard-driven window manager for macOS";

    package = lib.mkOption {
      type = lib.types.package;
      default = ssgPackages.${pkgs.stdenv.hostPlatform.system}.default;
      defaultText = lib.literalExpression "inputs.ssg.packages.\${system}.default";
      description = "The ssg to run.";
    };

    config = lib.mkOption {
      type = lib.types.nullOr (lib.types.either lib.types.path lib.types.lines);
      default = null;
      example = lib.literalExpression "./init.lua";
      description = ''
        {file}`~/.config/ssg/init.lua`, as a file or as text. Leave it null to
        manage that file yourself.
      '';
    };
  };

  config = lib.mkIf cfg.enable {
    home.packages = [ cfg.package ];

    xdg.configFile."ssg/init.lua" = lib.mkIf (cfg.config != null) (
      if lib.isString cfg.config then { text = cfg.config; } else { source = cfg.config; }
    );

    # The job `ssg service` manages, so the two never run side by side.
    launchd.agents.ssg = {
      enable = true;
      config = {
        Label = "dev.ssg";
        ProgramArguments = [
          (lib.getExe cfg.package)
          "daemon"
          "--config"
          "${config.xdg.configHome}/ssg/init.lua"
        ];
        RunAtLoad = true;
        KeepAlive = true;
        ProcessType = "Interactive";
        ThrottleInterval = 5;
        StandardOutPath = log;
        StandardErrorPath = log;
      };
    };
  };
}
