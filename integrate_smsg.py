def patch_file(path, replacements):
    with open(path, "r") as f:
        text = f.read()
    for desc, old, new in replacements:
        if new.strip() in text:
            print(f"[SKIP] {path}: {desc} (already applied)")
            continue
        assert old in text, f"[FAIL] {path}: could not find anchor for '{desc}'"
        text = text.replace(old, new, 1)
        print(f"[OK]   {path}: {desc}")
    with open(path, "w") as f:
        f.write(text)

# 1. src/bitcoinrpc.h: Declare the 13 smsg* RPC functions
patch_file("src/bitcoinrpc.h", [
    ("Declare smsg RPC functions",
     "extern json_spirit::Value getcheckpoint(const json_spirit::Array& params, bool fHelp);",
     "extern json_spirit::Value getcheckpoint(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgenable(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgdisable(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgoptions(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsglocalkeys(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgscanchain(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgscanbuckets(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgaddkey(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsggetpubkey(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgsend(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgsendanon(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsginbox(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgoutbox(const json_spirit::Array& params, bool fHelp);\n"
     "extern json_spirit::Value smsgbuckets(const json_spirit::Array& params, bool fHelp);")
])

# 2. src/bitcoinrpc.cpp: Register smsg* commands in vRPCCommands
patch_file("src/bitcoinrpc.cpp", [
    ("Register smsg RPC commands",
     '{ "walletlock",             &walletlock,             true,   false },',
     '{ "walletlock",             &walletlock,             true,   false },\n'
     '    { "smsgenable",             &smsgenable,             true,   false },\n'
     '    { "smsgdisable",            &smsgdisable,            true,   false },\n'
     '    { "smsgoptions",            &smsgoptions,            true,   false },\n'
     '    { "smsglocalkeys",          &smsglocalkeys,          true,   false },\n'
     '    { "smsgscanchain",          &smsgscanchain,          true,   false },\n'
     '    { "smsgscanbuckets",        &smsgscanbuckets,        true,   false },\n'
     '    { "smsgaddkey",             &smsgaddkey,             true,   false },\n'
     '    { "smsggetpubkey",          &smsggetpubkey,          true,   false },\n'
     '    { "smsgsend",               &smsgsend,               true,   false },\n'
     '    { "smsgsendanon",           &smsgsendanon,           true,   false },\n'
     '    { "smsginbox",              &smsginbox,              true,   false },\n'
     '    { "smsgoutbox",             &smsgoutbox,             true,   false },\n'
     '    { "smsgbuckets",            &smsgbuckets,            true,   false },')
])

# 3. src/main.cpp: Include smessage.h, scan accepted blocks, and dispatch P2P smsg messages
patch_file("src/main.cpp", [
    ("Include smessage.h in main.cpp", '#include "init.h"', '#include "init.h"\n#include "smessage.h"'),
    ("Hook SecureMsgScanBlock in CBlock::AcceptBlock", "    // Write block to history file", "    SecureMsgScanBlock(*this);\n\n    // Write block to history file"),
    ("Hook SecureMsgReceiveData in ProcessMessage", "    else\n    {\n        // Ignore unknown commands for extensibility\n    }", '    else if (strCommand == "smsgInv" || strCommand == "smsgShow" || strCommand == "smsgMatch"\n          || strCommand == "smsgPing" || strCommand == "smsgPong" || strCommand == "smsgDisabled"\n          || strCommand == "smsgIgnore" || strCommand == "smsgWant" || strCommand == "smsgMsg")\n    {\n        SecureMsgReceiveData(pfrom, strCommand, vRecv);\n    }\n    else\n    {\n        // Ignore unknown commands for extensibility\n    }'),
    ("Hook SecureMsgSendData in SendMessages", "        // Keep-alive ping. We send a nonce of zero because we don't use it anywhere", "        SecureMsgSendData(pto, fSendTrickle);\n\n        // Keep-alive ping. We send a nonce of zero because we don't use it anywhere")
])

# 4. src/wallet.cpp: Trigger SecureMsgWalletUnlocked() when wallet decrypts
patch_file("src/wallet.cpp", [
    ("Include smessage.h in wallet.cpp", '#include "walletdb.h"', '#include "walletdb.h"\n#include "smessage.h"'),
    ("Call SecureMsgWalletUnlocked on CWallet::Unlock", "            if (CCryptoKeyStore::Unlock(vMasterKey))\n                return true;", "            if (CCryptoKeyStore::Unlock(vMasterKey))\n            {\n                SecureMsgWalletUnlocked();\n                return true;\n            }")
])

# 5. src/qt/bitcoingui.h: Declare MessageModel, MessagePage, and Messages tab slots/actions
patch_file("src/qt/bitcoingui.h", [
    ("Forward-declare MessageModel and MessagePage", "class WalletModel;", "class WalletModel;\nclass MessageModel;\nclass MessagePage;"),
    ("Declare setMessageModel", "    void setWalletModel(WalletModel *walletModel);", "    void setWalletModel(WalletModel *walletModel);\n    void setMessageModel(MessageModel *messageModel);"),
    ("Add messageModel, messagePage, and messageAction members", "    WalletModel *walletModel;", "    WalletModel *walletModel;\n    MessageModel *messageModel;"),
    ("Add messagePage widget pointer", "    SendCoinsDialog *sendCoinsPage;", "    SendCoinsDialog *sendCoinsPage;\n    MessagePage *messagePage;"),
    ("Add messageAction pointer", "    QAction *addressBookAction;", "    QAction *addressBookAction;\n    QAction *messageAction;"),
    ("Declare gotoMessagesPage slot", "    void gotoSendCoinsPage();", "    void gotoSendCoinsPage();\n    void gotoMessagesPage();")
])

# 6. src/qt/bitcoingui.cpp: Instantiate MessagePage, wire toolbar/menu, and connect MessageModel
patch_file("src/qt/bitcoingui.cpp", [
    ("Include messagemodel.h and messagepage.h", '#include "walletmodel.h"', '#include "walletmodel.h"\n#include "messagemodel.h"\n#include "messagepage.h"'),
    ("Initialize messageModel and messagePage pointers in constructor", "    walletModel(0),", "    walletModel(0),\n    messageModel(0),"),
    ("Create messagePage and add to centralWidget", "    sendCoinsPage = new SendCoinsDialog(this);", "    sendCoinsPage = new SendCoinsDialog(this);\n    messagePage = new MessagePage(this);"),
    ("Add messagePage to QStackedWidget", "    centralWidget->addWidget(sendCoinsPage);", "    centralWidget->addWidget(sendCoinsPage);\n    centralWidget->addWidget(messagePage);"),
    ("Create messageAction in createActions", '    addressBookAction = new QAction(QIcon(":/icons/address-book"), tr("&Address Book"), this);', '    addressBookAction = new QAction(QIcon(":/icons/address-book"), tr("&Address Book"), this);\n    messageAction = new QAction(QIcon(":/icons/edit"), tr("&Messages"), this);\n    messageAction->setToolTip(tr("View and Send Encrypted messages"));\n    messageAction->setCheckable(true);\n    tabGroup->addAction(messageAction);'),
    ("Connect messageAction signals", "    connect(addressBookAction, SIGNAL(triggered()), this, SLOT(gotoAddressBookPage()));", '    connect(addressBookAction, SIGNAL(triggered()), this, SLOT(gotoAddressBookPage()));\n    connect(messageAction, SIGNAL(triggered()), this, SLOT(showNormalIfMinimized()));\n    connect(messageAction, SIGNAL(triggered()), this, SLOT(gotoMessagesPage()));'),
    ("Add messageAction to toolbar", "    toolbar->addAction(addressBookAction);", "    toolbar->addAction(addressBookAction);\n    toolbar->addAction(messageAction);"),
    ("Define setMessageModel and gotoMessagesPage", "void BitcoinGUI::gotoSendCoinsPage()", 'void BitcoinGUI::setMessageModel(MessageModel *messageModel)\n{\n    this->messageModel = messageModel;\n    if(messageModel)\n    {\n        messagePage->setModel(messageModel);\n    }\n}\n\nvoid BitcoinGUI::gotoMessagesPage()\n{\n    messageAction->setChecked(true);\n    centralWidget->setCurrentWidget(messagePage);\n\n    exportAction->setEnabled(true);\n    disconnect(exportAction, SIGNAL(triggered()), 0, 0);\n    connect(exportAction, SIGNAL(triggered()), messagePage, SLOT(exportClicked()));\n}\n\nvoid BitcoinGUI::gotoSendCoinsPage()')
])

# 7. src/qt/bitcoin.cpp: Instantiate MessageModel and attach to BitcoinGUI
patch_file("src/qt/bitcoin.cpp", [
    ("Include messagemodel.h in bitcoin.cpp", '#include "walletmodel.h"', '#include "walletmodel.h"\n#include "messagemodel.h"'),
    ("Create MessageModel and pass to window.setMessageModel", "                window.setWalletModel(&walletModel);", '                window.setWalletModel(&walletModel);\n                MessageModel messageModel(pwalletMain, &walletModel);\n                window.setMessageModel(&messageModel);')
])

print("\nAll 7 files patched successfully!")
