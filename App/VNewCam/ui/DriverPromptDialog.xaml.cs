using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using VNewCam.ViewModels;

namespace VNewCam
{

    /// <summary>首次启动驱动提示对话框：未装驱动且未"记住选择"时弹出。</summary>
    public partial class DriverPromptDialog : Window
    {
        private readonly MainViewModel _vm;

        public DriverPromptDialog(MainViewModel vm)
        {
            InitializeComponent();
            _vm = vm;
        }

        /// <summary>立即配置 → 打开驱动管理对话框。</summary>
        private async void ConfigureBtn_Click(object sender, RoutedEventArgs e)
        {
            await SaveRememberAsync();
            DialogResult = true;
        }

        /// <summary>暂不配置 → 进入主界面。</summary>
        private async void SkipBtn_Click(object sender, RoutedEventArgs e)
        {
            await SaveRememberAsync();
            DialogResult = false;
        }

        /// <summary>勾选"记住选择，不再提示"则持久化，之后启动不再询问。</summary>
        private async Task SaveRememberAsync()
        {
            if (RememberBox.IsChecked == true)
                await _vm.SetDriverPromptRememberedAsync(true);
        }
    }
}
