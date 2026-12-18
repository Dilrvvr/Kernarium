# SPDX-License-Identifier: GPL-2.0-or-later
# The words of the desktop's dialogs (kernarium-bazaar, kernarium-desktop-return), sourced by them. The language
# is the one the person chose in Steam, which kernarium-desktop-session exports as LANG; any other language is
# English. The desktop icons carry their own translations in their .desktop files.
case "${LANG:-}" in
ja | ja_*)
    MSG_RETURN_TITLE="ゲーミングモードに戻る"
    MSG_RETURN_INSTALLING="アプリをインストール中です。今戻るとインストールは中断され、あとからやり直す必要があります。"
    MSG_RETURN_NO_ANSWER="デスクトップが応答しません。このままゲーミングモードに戻りますか？保存していない内容は失われます。"
    MSG_RETURN_ANYWAY="このまま戻る"
    MSG_RETURN_STAY="デスクトップに残る"
    MSG_BAZAAR_START_FAIL="Bazaarを起動できませんでした。もう一度アイコンをクリックしてお試しください。"
    MSG_BAZAAR_ALREADY="Bazaarはすでにインストール中です。"
    MSG_BAZAAR_NO_SPACE="Bazaarをインストールする空き容量が足りません。容量を空けてから、もう一度アイコンをクリックしてください。"
    MSG_BAZAAR_OFFLINE="現在Flathubに接続できません。インターネットに接続してから、もう一度アイコンをクリックしてください。"
    MSG_BAZAAR_INSTALLING="FlathubからBazaarをインストールしています。数分かかることがあります。"
    MSG_BAZAAR_FAILED="Bazaarをインストールできませんでした。"
    MSG_BAZAAR_TRY_LATER="しばらくしてからもう一度お試しください。"
    ;;
zh_CN* | zh_SG*)
    MSG_RETURN_TITLE="返回游戏模式"
    MSG_RETURN_INSTALLING="仍有应用正在安装。现在返回会中断安装，之后需要重新开始。"
    MSG_RETURN_NO_ANSWER="桌面没有响应。要直接返回游戏模式吗？未保存的内容将会丢失。"
    MSG_RETURN_ANYWAY="仍然返回"
    MSG_RETURN_STAY="留在桌面"
    MSG_BAZAAR_START_FAIL="无法启动Bazaar。请点击图标重试。"
    MSG_BAZAAR_ALREADY="Bazaar已在安装中。"
    MSG_BAZAAR_NO_SPACE="空间不足，无法安装Bazaar。请释放一些空间后再点击图标重试。"
    MSG_BAZAAR_OFFLINE="暂时无法连接Flathub。请连上网络后再点击图标重试。"
    MSG_BAZAAR_INSTALLING="正在从Flathub安装Bazaar，可能需要几分钟。"
    MSG_BAZAAR_FAILED="无法安装Bazaar。"
    MSG_BAZAAR_TRY_LATER="请稍后重试。"
    ;;
zh_TW* | zh_HK* | zh_MO*)
    MSG_RETURN_TITLE="返回遊戲模式"
    MSG_RETURN_INSTALLING="仍有應用程式正在安裝。現在返回會中斷安裝，之後需要重新開始。"
    MSG_RETURN_NO_ANSWER="桌面沒有回應。要直接返回遊戲模式嗎？尚未儲存的內容將會遺失。"
    MSG_RETURN_ANYWAY="仍要返回"
    MSG_RETURN_STAY="留在桌面"
    MSG_BAZAAR_START_FAIL="無法啟動Bazaar。請點擊圖示重試。"
    MSG_BAZAAR_ALREADY="Bazaar已在安裝中。"
    MSG_BAZAAR_NO_SPACE="空間不足，無法安裝Bazaar。請釋出一些空間後再點擊圖示重試。"
    MSG_BAZAAR_OFFLINE="目前無法連線至Flathub。請連上網路後再點擊圖示重試。"
    MSG_BAZAAR_INSTALLING="正在從Flathub安裝Bazaar，可能需要幾分鐘。"
    MSG_BAZAAR_FAILED="無法安裝Bazaar。"
    MSG_BAZAAR_TRY_LATER="請稍後再試。"
    ;;
*)
    MSG_RETURN_TITLE="Return to Gaming Mode"
    MSG_RETURN_INSTALLING="An app is still installing. Returning now will stop it, and you'll need to start the install again later."
    MSG_RETURN_NO_ANSWER="The desktop isn't responding. Return to Gaming Mode anyway? Anything you haven't saved will be lost."
    MSG_RETURN_ANYWAY="Return anyway"
    MSG_RETURN_STAY="Stay on the desktop"
    MSG_BAZAAR_START_FAIL="Bazaar couldn't start. Click the icon to try again."
    MSG_BAZAAR_ALREADY="Bazaar is already being installed."
    MSG_BAZAAR_NO_SPACE="Not enough space to install Bazaar. Free up some space and click the icon again."
    MSG_BAZAAR_OFFLINE="Can't reach Flathub right now. Connect to the internet and click the icon again."
    MSG_BAZAAR_INSTALLING="Installing Bazaar from Flathub. This might take a few minutes."
    MSG_BAZAAR_FAILED="Couldn't install Bazaar. "
    MSG_BAZAAR_TRY_LATER="Try again later."
    ;;
esac
