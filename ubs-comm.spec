# add --with java_compile option, i.e. disable java_compile by default
%bcond_with java_compile

%global build_type %{?_build_type:%{_build_type}}
# 如果没有提供，则设置默认值
%if "%{build_type}" == ""
    %global build_type release
%endif

%global with_hcom_perf %{?_with_hcom_perf:%{_with_hcom_perf}}
# 如果没有提供，则设置默认值
%if "%{with_hcom_perf}" == ""
    %global with_hcom_perf 0
%endif

%global with_multicast %{?_with_multicast:%{_with_multicast}}
# 如果没有提供，则设置默认值
%if "%{with_multicast}" == ""
    %global with_multicast 1
%endif

%global with_htracer_cli %{?_with_htracer_cli:%{_with_htracer_cli}}
# 如果没有提供，则设置默认值
%if "%{with_htracer_cli}" == ""
    %global with_htracer_cli 1
%endif

%if %{undefined rpm_version}
    %define rpm_version 1.0.3
%endif

%if %{undefined rpm_release}
    %define rpm_release 7
%endif

%if %{undefined rpm_build_date}
    %define rpm_build_date %(date +"%%Y-%%m-%%d-%%H:%%M:%%S")
%endif

%if %{undefined package_name}
    %define package_name ubs-comm
%endif

%global package_suffix ubs-comm

Name:           %{package_suffix}
Version       : %{rpm_version}
Release       : %{rpm_release}%{?dist}
Summary:        HCOM
License        : GPL-2.0-only
Source0        : %{package_name}.tar.gz
BuildRoot      : %{_buildirootdir}/%{name}_%{version}-build
ExclusiveArch  : aarch64 x86_64

BuildRequires: make gcc gcc-c++ cmake libboundscheck rdma-core-devel
%ifarch aarch64
BuildRequires: umdk-urma-devel
%endif

Requires: libboundscheck
Requires: %{name}-lib = %{version}

%description
HCOM是一个适用于C/S架构应用程序的高性能通信库

%package devel
Summary: Development header files and dynamic library for HCOM
Requires:       %{name}-lib = %{version}

%description devel
This package contains development header files and dynamic library for HCOM

%package lib
Summary: Dynamic library for HCOM

%description lib
This package contains dynamic library for HCOM

%prep
%autosetup -p1 -b 0 -c -n %{name}

%build
cd %{_builddir}/%{name}
export HCOM_BUILD_RPM=off
export HCOM_BUILD_UB=on
export HCOM_BUILD_HTRACER=on
export HCOM_BUILD_MULTICAST=on
export HCOM_BUILD_TYPE=%{build_type}
%if %{with_hcom_perf}
export HCOM_BUILD_TOOLS_PERF=on
%endif
%if %{with java_compile}
export HCOM_BUILD_JAVA_SDK=ON
%endif
bash -x build.sh

%install
rm -rf %{buildroot}
mkdir -p %{buildroot}/usr/lib64/
mkdir -p %{buildroot}/usr/local/jars/hcom
mkdir -p %{buildroot}/usr/include/hcom/capi
mkdir -p %{buildroot}/usr/local/bin

cp %{_builddir}/%{package_name}/dist/hcom/lib/libhcom.so.0.0.1  %{buildroot}/usr/lib64/
ln -s libhcom.so.0.0.1 %{buildroot}%{_libdir}/libhcom.so.0
ln -s libhcom.so.0     %{buildroot}%{_libdir}/libhcom.so
cp %{_builddir}/%{package_name}/dist/hcom/lib/libhcom_static.a  %{buildroot}/usr/lib64/
cp -r %{_builddir}/%{package_name}/dist/hcom/include/hcom/*  %{buildroot}/usr/include/hcom/

%if %{with java_compile}
    cp %{_builddir}/%{package_name}/hcom/jars/*  %{buildroot}/usr/local/jars/hcom/
%endif

%if %{with_hcom_perf}
    cp -r %{_builddir}/%{package_name}/test/hcom/tools/perf_test/build/hcom_perf  %{buildroot}/usr/local/bin/
%endif

%if %{with_htracer_cli}
    cp -r %{_builddir}/%{package_name}/dist/hcom_3rdparty/hcom_tracer/htracer_cli  %{buildroot}/usr/local/bin/
%endif

# 主包仅依赖 lib 子包
%files
%defattr(-,root,root)
%doc

%files devel
%defattr(-,root,root)
%{_prefix}/include/hcom/capi/*.h
%{_prefix}/include/hcom/*.h
%if %{with_hcom_perf} || %{with_htracer_cli}
    %{_prefix}/local/bin/*
%endif
%{_prefix}/lib64/libhcom.so
%{_prefix}/lib64/libhcom_static.a
%if %{with java_compile}
    %{_prefix}/local/jars/hcom/*.jar
%endif
%if %{with_multicast}
    %{_prefix}/include/hcom/multicast/*.h
%endif

%files lib
%defattr(-,root,root)
%{_prefix}/lib64/libhcom.so.0
%{_prefix}/lib64/libhcom.so.0.0.1

%changelog
* Mon Dec 14 2026 Chenfeng Xie <xiechenfeng@huawei.com> - 1.0.3-7
- Code merge: sync ubsocket from Chenfeng_Xie/ubs-comm master 415a79a4
- Includes: switch epoll LT to ET; add Array data slot type and config

* Sun Dec 13 2026 Liu Junjun <liujunjun25@huawei.com> - 1.0.3-6
- Code merge: sync ubsocket and umq code from upstream master ed86970e

* Fri Dec 11 2026 Zhu Chenghao <zhuchenghao6@h-partners.com> - 1.0.3-5
- fix leaks of sock

* Tue Nov 10 2026 Zhu Chenghao <zhuchenghao6@h-partners.com> - 1.0.3-4
- bugfix

* Fri Oct 30 2026 Pan Hengzhi <panhengzhi@h-partners.com> - 1.0.3-3
- Add service and multicast c api

* Mon Oct 26 2026 Pan Hengzhi <panhengzhi@h-partners.com> - 1.0.3-2
- fix AsyncReply coredump

* Fri Oct 09 2026 Zhu Chenghao <zhuchenghao6@h-partners.com> - 1.0.3-1
- update form code master branch

* Wed Aug 19 2026 Zhu Chenghao <zhuchenghao6@h-partners.com> - 1.0.1-5
- improve RPM spec compliance

* Mon Aug 17 2026 Yan Kai <yankai63@h-partners.com> - 1.0.1-4
- magic failed bugfix

* Tue Aug 11 2026 Pan Hengzhi <panhengzhi@h-partners.com> - 1.0.1-3
- bugfix

* Wed Jul 14 2026 Zhu Chenghao <zhuchenghao6@h-partners.com> - 1.0.1-2
- Package init

* Wed Apr 29 2026 Liu Lianguang <liulianguang@huawei.com> - 1.0.1-1
- Package init
